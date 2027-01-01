#include "test_support/gpu/cuda_test_gate.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/core/tests/model_config_fixture.h"
#include "test_support/async/async_test_utils.hpp"
#include "training_gradient_fixture.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/training/training_observation.h"
#include "backend/models/rfdetr/training/detail/training_publication_timing.h"
#include "backend/models/rfdetr/training/tests/checkpoint/training_continuation_fixture.h"
#include "backend/models/rfdetr/training/tests/model_state_fixture.h"
#include "backend/models/rfdetr/training/optimization/training_ops_private.h"
#include <torch/csrc/distributed/c10d/Backend.hpp>
#include <torch/csrc/distributed/c10d/Store.hpp>
#include "backend/models/rfdetr/core/tests/checkpoint_fixture_support/checkpoint_fixture_support.h"
#include "backend/models/rfdetr/core/tests/training_fixture.h"
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "backend/models/rfdetr/training/distributed/detail/training_gradient_reducer.h"
#include "backend/models/rfdetr/training/detail/training_lanes.h"
#include "backend/models/rfdetr/training/input/detail/training_data_plan.h"
#include "backend/models/rfdetr/training/telemetry/training_metrics.h"
#include "backend/models/rfdetr/training/detail/training_model.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_snapshot.h"
#include "backend/models/rfdetr/core/detection_ops.h"
#include "backend/models/rfdetr/core/runtime.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/data/loading/dataset_index_schedule.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/data/tests/test_fixture.h"
#include "test_support/filesystem_test_utils.hpp"
#include "backend/models/rfdetr/training/detail/training_step.h"
#include "backend/models/rfdetr/training/optimization/native_optimizer_private.h"
#include "backend/models/rfdetr/training/optimization/model_ema.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/ml/cuda/tensor_readback.h"
#include <ATen/cuda/CUDAEvent.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include <ATen/CPUGeneratorImpl.h>
#include <ATen/Context.h>
#include <torch/csrc/autograd/custom_function.h>
#include <chrono>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <condition_variable>
#include <future>
#include <functional>
#include <exception>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <vector>
#include <set>
#include <atomic>
#include <semaphore>
#include <cuda.h>

namespace mmltk::backend::models::rfdetr::testsupport {
namespace tc = mmltk::backend::ml::cuda;

struct TrainingPreparationTestAccess final {
  static TrainingLanes& lanes(TrainingModel& model) { return model.test_lanes(); }

  static NativeRfDetrModel& model(TrainingLanes& lanes, std::size_t lane) {
    return lanes.test_model(lane);
  }

  static void before_count(TrainingLanes& lanes, std::function<void(std::size_t)> observer) {
    lanes.before_count_publication_ = std::move(observer);
  }

  static void observe(TrainingLanes& lanes, TrainingLanes::PreparationObserver observer) {
    lanes.preparation_completed_ = std::move(observer);
  }
};

DistributedContext TrainingDistributedTestAccess::backend(c10::intrusive_ptr<c10d::Backend> value,
                                                          int rank, int device) {
  return DistributedContext::from_backend(rank, 2, device, std::move(value));
}

c10::intrusive_ptr<c10d::Backend> TrainingDistributedTestAccess::backend(
    const DistributedContext& group) {
  return group.backend();
}

c10::intrusive_ptr<c10d::Store> TrainingDistributedTestAccess::store(
    const DistributedContext& group) {
  return group.store();
}

std::weak_ptr<const void> TrainingDistributedTestAccess::custody(const DistributedContext& group) {
  return group.transport_;
}

std::weak_ptr<const void> TrainingDistributedTestAccess::custody(
    const TrainingTargetCounts& counts) {
  return counts.state_;
}

std::weak_ptr<const void> TrainingDistributedTestAccess::custody(
    const TrainingMetricHandoff& metrics) {
  return metrics.impl_;
}

void TrainingDistributedTestAccess::retire(TrainingTargetCounts& counts) {
  counts.retire();
}

void TrainingDistributedTestAccess::retire(TrainingMetricHandoff& metrics) {
  metrics.retire();
}

bool TrainingDistributedTestAccess::terminal(const TrainingTargetCounts& counts) {
  return counts.retirement_.owner.fact().terminal;
}

bool TrainingDistributedTestAccess::terminal(const TrainingMetricHandoff& metrics) {
  return metrics.retirement_.owner.fact().terminal;
}

struct TrainingGradientReducerTestAccess {
  static std::weak_ptr<const void> custody(const TrainingGradientReducer& reducer) {
    return reducer.impl_;
  }

  static void retire(TrainingGradientReducer& reducer) { reducer.retire(); }

  static auto fact(const TrainingGradientReducer& reducer) {
    return reducer.retirement_.owner.fact();
  }
};

namespace {
void require(bool condition, const std::string& message) {
  if (!condition)
    throw std::runtime_error(message);
}

void accumulate_slice(TrainingMetricHandoff& metrics, const torch::Tensor& loss, double matched,
                      double errors, double cardinality, double images) {
  const auto scalar = [&](double value) {
    return torch::full({}, value, loss.options());
  };
  DetectionStatisticsPacket::Tensors statistics;
  DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::class_error_sum>(statistics,
                                                                                   scalar(errors));
  DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::matched_count>(statistics,
                                                                                 scalar(matched));
  DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::cardinality_error_sum>(
      statistics, scalar(cardinality));
  DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::image_count>(statistics,
                                                                               scalar(images));
  TrainingScalarPacket::Tensors scalars;
  TrainingScalarPacket::set<^^TrainingScalars::class_error>(
      scalars, scalar(matched ? errors / matched : 100));
  TrainingScalarPacket::set<^^TrainingScalars::cardinality_error>(scalars,
                                                                  scalar(cardinality / images));
  metrics.accumulate(loss, loss, loss, scalars, statistics);
}

void finish_gradients(TrainingGradientReducer& reducer, int device) {
  static_cast<void>(reducer.finish_attempt());
  // Standalone gradient fixtures have no metric consumer; settle their caller
  // stream explicitly before exercising the same CPU usage projection.
  tc::getCurrentCUDAStream(tc::checked_device_index(device)).synchronize();
  reducer.finalize_attempt();
}

void equal(const torch::Tensor& actual, const torch::Tensor& expected, const char* message) {
  require(actual.defined() == expected.defined(), message);
  if (actual.defined())
    require(torch::allclose(actual, expected, 2e-5, 2e-6), message);
}

void compare_trajectory_archive(torch::serialize::InputArchive& expected_archive,
                                torch::serialize::InputArchive& actual_archive) {
  compare_checkpoint_archive(expected_archive, actual_archive,
                             [](const auto& name, const auto& expected, const auto& actual) {
                               const auto message = "trajectory state differs at " + name;
                               require(expected.scalar_type() == actual.scalar_type() &&
                                           expected.sizes() == actual.sizes(),
                                       message.c_str());
                               if (expected.is_floating_point())
                                 equal(actual, expected, message.c_str());
                               else
                                 require(torch::equal(actual, expected), message.c_str());
                             });
}

torch::OrderedDict<std::string, torch::Tensor> inventory(int device, double initial) {
  auto options = torch::TensorOptions().device(tc::cuda_device(device)).dtype(torch::kFloat32);
  torch::OrderedDict<std::string, torch::Tensor> result;
  result.insert("transformer.decoder.linear.weight",
                torch::full({2, 2}, initial, options).set_requires_grad(true));
  result.insert("sometimes.bias", torch::full({2}, initial + .1, options).set_requires_grad(true));
  result.insert("unused.weight", torch::full({2}, initial - .1, options).set_requires_grad(true));
  result.insert("backbone.0.encoder.weight", torch::full({2, 2}, initial + .2, options));
  return result;
}

std::vector<std::vector<torch::Tensor>> lane_leaves(const NativeOptimizer& optimizer,
                                                    std::size_t count) {
  std::vector<std::vector<torch::Tensor>> result(count);
  for (auto& lane : result)
    for (const auto& value : optimizer.parameters())
      lane.push_back(value.detach().clone().set_requires_grad(true));
  return result;
}

std::int64_t targets(std::size_t microbatch, std::size_t image) {
  return microbatch == 0 ? 0 : (microbatch + image) % 3;
}

torch::Tensor objective(const std::vector<torch::Tensor>& leaves, std::size_t micro,
                        TrainingRankSlice slice, const torch::Tensor& count, int criterion) {
  // Includes background-only and rank-local unused leaves. The three distinct
  // criterion denominators are ordinary, MatchFree, and denoising.
  const auto denominator = criterion == 0   ? (count * 3).clamp_min(1)
                           : criterion == 1 ? count.clamp_min(1) * 3
                                            : (count * 2).clamp_min(1);
  auto loss = leaves[0].sum() * 0;
  for (std::size_t image = slice.begin; image < slice.begin + slice.count; ++image) {
    const auto coefficient = .2 + .03 * static_cast<double>(micro + image);
    loss = loss + (leaves[0] * coefficient).square().sum() / denominator;
    if (image % 2)
      loss = loss + leaves[1].square().sum() / denominator;
    if (leaves.size() > 3)
      loss = loss + leaves[3].square().sum() * .07 / denominator;
  }
  return loss;
}

void restore_optimizer(NativeOptimizer& optimizer) {
  auto loaded = optimizer_checkpoint(optimizer);
  optimizer.load(loaded);
}

struct BackwardGate {
  explicit BackwardGate(int device)
      : stream(tc::getStreamFromPool(false, tc::checked_device_index(device))) {}

  tc::TorchCudaStream stream;
  at::cuda::CUDAEvent event;
  std::mutex mutex;
  std::condition_variable changed;
  bool entered = false, released = false;
  std::exception_ptr failure;

  void enter() {
    // Queue an actual CUDA completion event behind a held host callback, only
    // after the early backward branch has run. The late autograd derivative
    // cannot proceed until the test releases this device event.
    const auto status = cudaLaunchHostFunc(
        stream.stream(),
        [](void* context) {
          auto& gate = *static_cast<BackwardGate*>(context);
          std::unique_lock lock(gate.mutex);
          gate.changed.wait(lock, [&] { return gate.released; });
        },
        this);
    require(status == cudaSuccess, "could not hold late backward CUDA event");
    event.record(stream);
    {
      std::lock_guard lock(mutex);
      entered = true;
      changed.notify_all();
    }
    event.synchronize();
    std::lock_guard lock(mutex);
    if (failure)
      std::rethrow_exception(failure);
  }

  void release(std::exception_ptr error = {}) {
    std::lock_guard lock(mutex);
    if (error && !failure)
      failure = error;
    released = true;
    changed.notify_all();
  }

  bool await() {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(20), [&] { return entered; });
  }
};

class LateBackward final : public torch::autograd::Function<LateBackward> {
public:
  static torch::Tensor forward(torch::autograd::AutogradContext* context, torch::Tensor input,
                               std::int64_t gate) {
    context->saved_data["gate"] = gate;
    return input.clone();
  }

  static torch::autograd::variable_list backward(torch::autograd::AutogradContext* context,
                                                 torch::autograd::variable_list gradients) {
    // The device event holds the actual late autograd node. There is no
    // future-completion surrogate; the early bucket must launch meanwhile.
    reinterpret_cast<BackwardGate*>(context->saved_data["gate"].toInt())->enter();
    return {gradients[0], torch::Tensor{}};
  }
};

// Own the readiness event and worker through the deliberately held derivative,
// including assertion/exception unwinding before the fixture releases its gate.
class HeldGradientBackward final {
public:
  HeldGradientBackward(int device, tc::TorchCudaStream launch, TrainingGradientReducer& reducer,
                       const std::vector<torch::Tensor>& parameters,
                       std::function<torch::Tensor()> late_input, torch::Tensor early)
      : gate(device),
        worker_stream(tc::getStreamFromPool(false, tc::checked_device_index(device))) {
    ready_.record(launch);
    future = mmltk::testsupport::launch_async([this, &reducer, &parameters,
                                               late_input = std::move(late_input),
                                               early = std::move(early)] {
      tc::TorchCudaStreamGuard stream(worker_stream);
      ready_.block(worker_stream);
      // Build the late branch first; autograd prioritizes the later independent early branch.
      auto delayed = LateBackward::apply(late_input(), reinterpret_cast<std::int64_t>(&gate));
      auto loss = (delayed + early.square()).sum();
      reducer.arm(0);
      static_cast<void>(TrainingStep(1, 1, false, at::kFloat).gradients(loss, parameters));
      reducer.collect(0);
    });
  }

  ~HeldGradientBackward() {
    gate.release();
    if (future.valid())
      try {
        future.get();
      } catch (...) {
      }
  }

  HeldGradientBackward(const HeldGradientBackward&) = delete;
  HeldGradientBackward& operator=(const HeldGradientBackward&) = delete;
  BackwardGate gate;
  tc::TorchCudaStream worker_stream;
  std::future<void> future;

private:
  at::cuda::CUDAEvent ready_;
};

void mixed_early_bucket_overlap(const DistributedContext& distributed, int device) {
  const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
  // CLEANUP-IGNORE: These are explicit strided tensor inputs to different optimizer ordering and staging tests.
  const auto options = torch::TensorOptions().device(tc::cuda_device(device));
  auto late = torch::ones({3, 2}, options).transpose(0, 1).detach().set_requires_grad(true);
  auto wide = torch::ones({2, 3}, options.dtype(torch::kFloat64)).set_requires_grad(true);
  auto early = torch::ones_like(late).set_requires_grad(true);
  auto unused = torch::ones({2}, options).set_requires_grad(true);
  std::vector<torch::Tensor> parameters{unused, late, wide, early};
  TrainingGradientReducer reducer(distributed, device, launch, {"unused", "late", "wide", "early"},
                                  parameters, {parameters}, 128);
  reducer.begin_attempt(2);
  reducer.contribute_empty();
  reducer.enable_gradient_launch_after_counts();
  HeldGradientBackward backward(
      device, launch, reducer, parameters, [&] { return late + wide; }, early);
  auto& gate = backward.gate;
  auto& future = backward.future;
  const bool entered = gate.await();
  const auto launched_while_held = reducer.launched_buckets();
  gate.release();
  future.get();
  finish_gradients(reducer, device);
  require(entered && launched_while_held == 1,
          "interleaved dtype early bucket did not launch during held late backward");
  require(reducer.bucket_count() == 3,
          "interleaved dtype regions lost contiguous backward ordering");
  require(late.grad().strides() == late.strides(),
          "interleaved bucket lost dense parameter strides");
  equal(early.grad(), torch::full_like(early, 2 * distributed.world_size),
        "interleaved early SUM differs");
  equal(late.grad(), torch::full_like(late, distributed.world_size),
        "interleaved late SUM differs");
  equal(wide.grad(), torch::full_like(wide, distributed.world_size),
        "interleaved FP64 SUM differs");
  require(!unused.grad().defined(), "interleaved unused parameter acquired a gradient");
}
}  // namespace

void exercise_training_initialization(const DistributedContext& distributed, int device) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  torch::manual_seed(713);
  auto config = test_support::small_first_preset_config();
  config.num_classes = 3;
  config.dec_layers = 1;
  config.group_detr = 1;
  config.training_supervision.assignment = TrainAssignmentKind::MatchFree;
  config.training_supervision.denoising.enabled = true;
  NativeRfDetrModel model(config, synthetic_training_layout(2));
  model.initialize_training_supervision(713);
  agree_model_inventory(distributed, model, "fixture-full-model");
  model.to(tc::cuda_device(device));
  std::vector<torch::Tensor> before;
  const auto prepare = [&](const auto& inventory) {
    torch::NoGradGuard no_grad;
    for (const auto& item : inventory) {
      before.push_back(item.value().detach().clone());
      if (distributed.rank)
        item.value().fill_(17);
    }
  };
  prepare(model.named_parameters(true));
  prepare(model.named_buffers(true));
  broadcast_training_model(distributed, model);
  std::size_t index = 0;
  auto valid =
      torch::ones({}, torch::TensorOptions().device(tc::cuda_device(device)).dtype(torch::kBool));
  const auto verify = [&](const auto& inventory) {
    for (const auto& item : inventory)
      valid.logical_and_(item.value().eq(before[index++]).all());
  };
  verify(model.named_parameters(true));
  verify(model.named_buffers(true));
  require(valid.item<bool>(), "full named model initialization broadcast differs");
  ModelEma ema(model.parameters(), .9, 3);
  for (std::size_t parameter = 0; parameter < ema.shadow_params().size(); ++parameter)
    equal(ema.shadow_params()[parameter], before[parameter],
          "EMA did not capture admitted broadcast initialization");
}

void exercise_early_bucket_overlap(const DistributedContext& distributed, int device,
                                   bool abort_after_launch) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
  auto late =
      torch::ones({4}, torch::TensorOptions().device(tc::cuda_device(device)).requires_grad(true));
  auto early = late.detach().clone().set_requires_grad(true);
  std::vector<torch::Tensor> parameters{late, early};
  TrainingGradientReducer reducer(distributed, device, launch, {"late", "early"}, parameters,
                                  {parameters}, 16);
  reducer.begin_attempt(2);
  reducer.contribute_empty();
  auto count = torch::zeros({1}, late.options().requires_grad(false));
  distributed_all_reduce_tensor(distributed, count);
  reducer.enable_gradient_launch_after_counts();
  HeldGradientBackward backward(device, launch, reducer, parameters, [&] { return late; }, early);
  auto& gate = backward.gate;
  auto& future = backward.future;
  const auto& worker_stream = backward.worker_stream;
  const bool entered = gate.await();
  const auto launched_while_held = reducer.launched_buckets();
  if (abort_after_launch && entered && launched_while_held == 1) {
    const auto custody = TrainingGradientReducerTestAccess::custody(reducer);
    std::exception_ptr failure;
    try {
#if defined(USE_C10D_NCCL)
      if (distributed.enabled && distributed.rank != 0) {
        gate.release();
        future.get();
        // The late bucket has no rank-zero counterpart. Tell the initiating
        // rank that this peer is now waiting for real collective completion.
        TrainingDistributedTestAccess::store(distributed)
            ->set("failure-peer-waiting", std::vector<std::uint8_t>{1});
        finish_gradients(reducer, device);
        throw std::runtime_error("cancelled peer unexpectedly completed its collective");
      }
      if (distributed.enabled)
        static_cast<void>(
            TrainingDistributedTestAccess::store(distributed)->get("failure-peer-waiting"));
#endif
      throw std::runtime_error("injected failure after early gradient bucket");
    } catch (...) {
      failure = std::current_exception();
      // Release the fixture's CUDA host callback before NCCL abort can wait for
      // device cleanup. The injected failure already occurred with only the early
      // bucket launched. Fail the held derivative before it can submit another
      // bucket, even if its worker wakes before abort closes reducer admission.
      gate.release(failure);
      reducer.abort(failure);
    }
    gate.release();
    if (future.valid())
      try {
        future.get();
      } catch (...) {
      }
    worker_stream.synchronize();
    TrainingGradientReducerTestAccess::retire(reducer);
    if (distributed.enabled) {
      require(TrainingGradientReducerTestAccess::fact(reducer).terminal && !custody.expired(),
              "aborted NCCL bucket/model custody was reclaimed without physical completion");
      require(late.use_count() >= 4 && early.use_count() >= 4,
              "terminal reducer lost its master and lane leaf references");
    } else {
      require(custody.expired(), "settled local reducer custody was unnecessarily retained");
    }
    std::fprintf(stderr, "early bucket failure custody verified on rank %d\n", distributed.rank);
    std::rethrow_exception(failure);
  }
  gate.release();
  future.get();
  finish_gradients(reducer, device);
  require(entered, "late backward did not reach its hold event");
  require(launched_while_held == 1, "early bucket did not launch while late backward was held");
  equal(early.grad(), torch::full_like(early, 2 * distributed.world_size),
        "early NCCL SUM differs");
  equal(late.grad(), torch::full_like(late, distributed.world_size), "late NCCL SUM differs");
  mixed_early_bucket_overlap(distributed, device);
}

void exercise_bounded_gradient_buckets(int device) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  const DistributedContext distributed;
  // CLEANUP-IGNORE: These are explicit strided tensor inputs to different optimizer ordering and staging tests.
  const auto options = torch::TensorOptions().device(tc::cuda_device(device));
  auto first = torch::ones({3, 2}, options).transpose(0, 1).detach().set_requires_grad(true);
  auto second = torch::ones_like(first).set_requires_grad(true);
  std::vector<torch::Tensor> parameters{first, second};
  constexpr std::size_t limit = 32;  // Each tensor is 24 bytes, together 48.
  TrainingGradientReducer reducer(distributed, device,
                                  tc::getCurrentCUDAStream(tc::checked_device_index(device)),
                                  {"first", "second"}, parameters, {parameters}, limit);
  require(reducer.bucket_count() == 2,
          "individually fitting tensors exceeded the combined byte limit");
  const void* first_storage = nullptr;
  const void* second_storage = nullptr;
  for (int attempt = 1; attempt <= 2; ++attempt) {
    reducer.begin_attempt(1);
    reducer.enable_gradient_launch_after_counts();
    reducer.arm(0);
    static_cast<void>(TrainingStep(1, 1, false, at::kFloat)
                          .gradients((first.square().sum() + second.sum()) * attempt, parameters));
    reducer.collect(0);
    finish_gradients(reducer, device);
    equal(first.grad(), torch::full_like(first, 2 * attempt),
          "bounded bucket reused stale gradient values");
    equal(second.grad(), torch::full_like(second, attempt), "bounded second gradient differs");
    for (const auto& parameter : parameters) {
      require(parameter.grad().storage().nbytes() <= limit,
              "bounded gradient storage exceeded configured bytes");
      require(parameter.grad().strides() == parameter.strides(),
              "bounded gradient lost parameter strides");
    }
    if (attempt == 1) {
      first_storage = first.grad().data_ptr();
      second_storage = second.grad().data_ptr();
    } else
      require(
          first_storage == first.grad().data_ptr() && second_storage == second.grad().data_ptr(),
          "settled bucket storage was not reused");
  }
}

void exercise_direct_gradients(int device) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
  const auto producer = tc::getStreamFromPool(false, tc::checked_device_index(device));
  const auto options =
      torch::TensorOptions().device(tc::cuda_device(device)).dtype(torch::kFloat32);
  auto exclusive = torch::full({4}, 3, options).set_requires_grad(true);
  auto expanded = torch::full({4}, 5, options).set_requires_grad(true);
  auto unused = torch::full({4}, 7, options).set_requires_grad(true);
  std::vector<torch::Tensor> parameters{exclusive, expanded, unused};
  TrainingGradientReducer reducer({}, device, launch, {"exclusive", "expanded", "unused"},
                                  parameters, {parameters});
  TrainingMetricHandoff metrics(device);
  GradScaler scaler(true, 8);
  const void* produced = nullptr;
  const auto hook = exclusive.register_hook([&](const torch::Tensor& gradient) {
    produced = gradient.const_data_ptr();
    return gradient;
  });
  for (int attempt = 0; attempt < 3; ++attempt) {
    reducer.begin_attempt(1);
    metrics.begin_attempt(1);
    reducer.enable_gradient_launch_after_counts();
    at::cuda::CUDAEvent ready;
    ready.record(launch);
    std::vector<torch::Tensor> returned;
    {
      tc::TorchCudaStreamGuard stream(producer);
      ready.block(producer);
      const auto loss = exclusive.square().sum() + expanded.sum();
      reducer.arm(0);
      // Keeping a borrowed autograd result alive must prohibit direct mutation.
      returned =
          TrainingStep(1, scaler.current_scale(), false, at::kFloat).gradients(loss, parameters);
      if (attempt != 1)
        returned.clear();
      reducer.collect(0);
    }
    const auto& gradients = reducer.finish_attempt();
    require(gradients.size() == 2, "direct finite-check inventory includes an unused parameter");
    require((gradients.front().const_data_ptr() == produced) == (attempt != 1),
            "direct storage admission ignored exclusive derivative ownership");
    require(reducer.launched_buckets() == 0,
            "single-producer local attempt launched gradient buckets");
    for (const auto& parameter : parameters)
      require(!parameter.grad().defined(),
              "direct handoff published optimizer gradients too early");
    const auto found_inf = scaler.check_and_unscale_gradients_(gradients, exclusive.device());
    metrics.accumulate_empty();
    const auto snapshot = metrics.complete_step(found_inf, 1, attempt + 1);
    reducer.finalize_attempt();
    require(snapshot.gradients_finite && !unused.grad().defined(),
            "direct gradients lost finite/unused semantics");
    if (!returned.empty())
      equal(returned.front(), torch::full_like(exclusive, 48),
            "unscale mutated an externally retained derivative");
    equal(exclusive.grad(), torch::full_like(exclusive, 6), "direct unscale differs");
    equal(expanded.grad(), torch::ones_like(expanded),
          "expanded derivative was not safely materialized");
    require(exclusive.eq(3).all().item<bool>() && expanded.eq(5).all().item<bool>(),
            "gradient preparation changed model parameters");
  }
  exclusive.remove_hook(hook);
  // Zero-image single-rank admission still closes without creating a gradient.
  reducer.begin_attempt(1);
  reducer.contribute_empty();
  reducer.enable_gradient_launch_after_counts();
  require(reducer.finish_attempt().empty(), "empty direct contribution acquired a gradient");
  reducer.finalize_attempt();
  for (const auto& parameter : parameters)
    require(!parameter.grad().defined(), "empty direct attempt retained a preceding gradient");
}

void exercise_gradient_trajectory(const DistributedContext& distributed, int device,
                                  const TrainRequest* placement) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
  {
    const auto options = torch::TensorOptions().device(tc::cuda_device(device));
    auto strided = torch::arange(6, options.dtype(torch::kFloat32))
                       .reshape({2, 3})
                       .transpose(0, 1)
                       .detach()
                       .set_requires_grad(true);
    auto wide = torch::full({4}, .7, options.dtype(torch::kFloat64)).set_requires_grad(true);
    auto unused = torch::ones({2}, options.dtype(torch::kFloat32)).set_requires_grad(true);
    std::vector<torch::Tensor> parameters{strided, wide, unused};
    TrainingGradientReducer reducer(distributed, device, launch, {"strided", "wide", "unused"},
                                    parameters, {parameters}, 16);
    reducer.begin_attempt(2);
    reducer.enable_gradient_launch_after_counts();
    for (int contribution = 0; contribution < 2; ++contribution) {
      reducer.arm(0);
      static_cast<void>(TrainingStep(2, 1, false, at::kFloat)
                            .gradients(strided.square().sum() + wide.square().sum(), parameters));
      reducer.collect(0);
    }
    finish_gradients(reducer, device);
    require(strided.grad().strides() == strided.strides(),
            "reducer lost a dense noncontiguous parameter stride");
    require(wide.grad().scalar_type() == torch::kFloat64 && !unused.grad().defined(),
            "mixed buckets lost dtype or global unused semantics");
    equal(strided.grad(), strided.detach() * distributed.world_size,
          "strided c10d bucket SUM differs");
    equal(wide.grad(), wide.detach() * distributed.world_size,
          "mixed-dtype c10d bucket SUM differs");
  }
  const std::size_t k =
      placement ? derive_execution_facts(*placement, 0).microbatches_per_attempt : 3 * 2;
  for (const auto kind :
       {TrainOptimizerKind::AdamW, TrainOptimizerKind::Muon, TrainOptimizerKind::SGD})
    for (const std::size_t control_batch : {1U, 3U})
      for (const std::size_t capacity : {1U, 2U}) {
        if (placement && (control_batch != 1 || capacity != 1))
          continue;
        const auto batch = placement ? placement->batch_size : control_batch;
        TrainRequest request = placement ? *placement : TrainRequest{};
        request.lanes = placement ? placement->lanes : 3;
        request.grad_accum_steps = placement ? placement->grad_accum_steps : 2;
        request.batch_size = batch;
        if (!placement) {
          request.device_id = device;
          request.distributed_worker = distributed.enabled;
          request.distributed_rank = distributed.rank;
          request.distributed_world_size = distributed.world_size;
        }
        const TrainingBatchPartition partition(request);
        const auto slice = partition.slice(distributed.rank);
        request.recipe.optimizer = kind;
        request.recipe.lr = .003;
        request.recipe.lr_encoder = .0003;
        request.recipe.lr_scheduler = TrainLrSchedulerKind::Step;
        request.recipe.warmup_epochs = 0;
        request.fused_optimizer = false;
        auto working = inventory(device, distributed.rank == 0 ? .3 : .9);
        std::vector<torch::Tensor> initial;
        for (const auto& item : working)
          initial.push_back(item.value());
        broadcast_training_tensors(distributed, initial);
        auto integer_buffer = torch::full(
            {2}, distributed.rank == 0 ? 7 : 11,
            torch::TensorOptions().device(tc::cuda_device(device)).dtype(torch::kInt64));
        broadcast_training_tensors(distributed, {integer_buffer});
        require(integer_buffer.eq(7).all().item<bool>(),
                "initial nonfloating buffer broadcast differs");
        auto reference = inventory(device, .3);
        auto built = build_optimizer(working, request),
             reference_built = build_optimizer(reference, request);
        auto& optimizer = built.optimizer;
        auto& expected_optimizer = reference_built.optimizer;
        const auto physical = placement
                                  ? static_cast<std::size_t>(training_execution_lanes(request))
                                  : (distributed.rank == 0 ? capacity : 1U);
        auto facts = derive_execution_facts(request, 0);
        facts.admitted_capacity = physical;
        require(facts.microbatches_per_attempt == k && facts.effective_batch_per_model == batch * k,
                "physical capacity changed logical K or batch");
        auto leaves = lane_leaves(optimizer, physical);
        TrainingGradientReducer reducer(distributed, device, launch, optimizer.parameter_names(),
                                        optimizer.parameters(), leaves, 16);
        TrainingTargetCounts counts(physical, k, device, distributed);
        TrainingMetricHandoff metrics(device);
        metrics.reset_epoch();
        require(metrics.epoch_average() == 0 && metrics.state().microbatches == 0,
                "empty settled epoch mean differs");
        GradScaler scaler(true, 128, 2, .5, 2), expected_scaler(true, 128, 2, .5, 2);
        ModelEma ema(optimizer.eligible_parameters(), .9, 3),
            expected_ema(expected_optimizer.eligible_parameters(), .9, 3);
        TrainingSchedule schedule(request.recipe, built.base_lrs, built.roles, 2, 4 * k, k);
        schedule.begin_epoch(0);
        double epoch_loss = 0, epoch_class_error = 0, epoch_cardinality = 0;
        for (std::size_t attempt = 0; attempt < 4; ++attempt) {
          if (attempt == 2) {
            restore_optimizer(optimizer);
            const auto saved_metrics = metrics.state();
            const auto saved_mean = metrics.epoch_average();
            metrics.restore_epoch(saved_metrics);
            require(metrics.state().microbatches == attempt * k &&
                        metrics.epoch_average() == saved_mean,
                    "restored epoch prefix changed its settled temporal mean");
            const auto saved = schedule.state();
            schedule.restore(saved);
            scaler.load_state(scaler.current_scale(), scaler.growth_tracker());
            std::vector<torch::Tensor> cpu_shadow;
            for (const auto& tensor : ema.shadow_params())
              cpu_shadow.push_back(tensor.cpu());
            ema = ModelEma::from_cpu_shadow(optimizer.eligible_parameters(), cpu_shadow, .9, 3,
                                            ema.completed_updates());
          }
          if (attempt == 3) {
            working["backbone.0.encoder.weight"].set_requires_grad(true);
            reference["backbone.0.encoder.weight"].set_requires_grad(true);
            optimizer.zero_grad(true);
            expected_optimizer.zero_grad(true);
            optimizer.activate();
            expected_optimizer.activate();
            leaves = lane_leaves(optimizer, physical);
            reducer.rebuild(optimizer.parameter_names(), optimizer.parameters(), leaves);
          }
          {
            torch::NoGradGuard no_grad;
            for (auto& lane : leaves)
              for (std::size_t p = 0; p < lane.size(); ++p)
                lane[p].copy_(optimizer.parameters()[p]);
          }
          at::cuda::CUDAEvent parameters_ready;
          parameters_ready.record(launch);
          reducer.begin_attempt(k);
          counts.begin_attempt();
          metrics.begin_attempt(k);
          expected_optimizer.zero_grad(true);
          double attempt_loss = 0;
          for (std::size_t start = 0; start < k; start += physical) {
            const auto slots = std::min(physical, k - start);
            counts.begin_wave(slots);
            std::vector<std::future<torch::Tensor>> futures(slots);
            std::vector<std::promise<void>> completed(slots);
            std::vector<std::shared_future<void>> completion;
            for (auto& promise : completed)
              completion.push_back(promise.get_future().share());
            for (std::size_t reverse = slots; reverse > 0; --reverse) {
              const auto lane = reverse - 1, micro = start + lane;
              std::int64_t local_count = 0;
              for (std::size_t image = slice.begin; image < slice.begin + slice.count; ++image)
                local_count += targets(micro, image);
              counts.publish(lane, local_count);
              if (!slice.count) {
                reducer.contribute_empty();
                continue;
              }
              futures[lane] = mmltk::testsupport::launch_async([&, lane, micro] {
                try {
                  tc::TorchCudaStreamGuard stream(
                      tc::getStreamFromPool(false, tc::checked_device_index(device)));
                  parameters_ready.block(
                      tc::getCurrentCUDAStream(tc::checked_device_index(device)));
                  const auto normalizer = counts.consume(
                      lane, tc::getCurrentCUDAStream(tc::checked_device_index(device)).stream());
                  auto loss = objective(leaves[lane], micro, slice, normalizer.target_count,
                                        static_cast<int>(attempt % 3));
                  reducer.arm(lane);
                  static_cast<void>(TrainingStep(k, scaler.current_scale(), false, at::kFloat)
                                        .gradients(loss, leaves[lane]));
                  reducer.collect(lane);
                  // Physically settle this test-only return before its scalar is borrowed.
                  tc::getCurrentCUDAStream(tc::checked_device_index(device)).synchronize();
                  if (lane + 1 < slots)
                    completion[lane + 1].get();
                  completed[lane].set_value();
                  return loss.detach();
                } catch (...) {
                  completed[lane].set_exception(std::current_exception());
                  counts.fail(std::current_exception());
                  reducer.abort(std::current_exception());
                  throw;
                }
              });
            }
            counts.resolve();
            if (start + slots == k)
              reducer.enable_gradient_launch_after_counts();
            for (std::size_t lane = 0; lane < slots; ++lane) {
              const auto micro = start + lane;
              if (futures[lane].valid()) {
                const auto loss = futures[lane].get();
                double matched = 0, errors = 0, cardinality = 0;
                for (std::size_t image = slice.begin; image < slice.begin + slice.count; ++image) {
                  matched += static_cast<double>(targets(micro, image));
                  errors +=
                      static_cast<double>(targets(micro, image)) * static_cast<double>(10 + image);
                  cardinality += static_cast<double>(image + 1);
                }
                accumulate_slice(metrics, loss, matched, errors, cardinality,
                                 static_cast<double>(slice.count));
              } else
                metrics.accumulate_empty();
              std::int64_t global_count = 0;
              for (std::size_t image = 0; image < batch; ++image)
                global_count += targets(micro, image);
              const auto loss =
                  objective(expected_optimizer.parameters(), micro, {0, batch},
                            torch::full({}, global_count,
                                        working.begin()->value().options().requires_grad(false)),
                            static_cast<int>(attempt % 3));
              TrainingStep(k, expected_scaler.current_scale(), false, at::kFloat).backward(loss);
              attempt_loss += loss.detach().item<double>();
              schedule.consume_microbatch();
              double errors = 0, cardinality = 0;
              for (std::size_t image = 0; image < batch; ++image) {
                errors +=
                    static_cast<double>(targets(micro, image)) * static_cast<double>(10 + image);
                cardinality += static_cast<double>(image + 1);
              }
              epoch_class_error += global_count ? errors / static_cast<double>(global_count) : 100;
              epoch_cardinality += cardinality / static_cast<double>(batch);
            }
            counts.end_wave();
          }
          counts.finish_attempt();
          const auto& gradients = reducer.finish_attempt();
          std::size_t checked = 0;
          for (std::size_t p = 0; p < optimizer.parameters().size(); ++p) {
            require(!optimizer.parameters()[p].grad().defined(),
                    "gradient handoff projected usage before the numerical boundary");
            const auto& expected = expected_optimizer.parameters()[p].grad();
            if (distributed.enabled || expected.defined()) {
              if (expected.defined())
                equal(gradients.at(checked), expected,
                      "fixed-K global gradients differ across capacity/rank slicing");
              else
                require(gradients.at(checked).eq(0).all().item<bool>(),
                        "globally unused finite-check view is not zero");
              ++checked;
            }
          }
          require(checked == gradients.size(), "reducer finite-check inventory differs");
          // Inject an overflow on one rank only after SUM, so the finite control
          // itself must agree the skipped update and scaler/EMA clocks.
          if (attempt == 1 && distributed.rank == distributed.world_size - 1)
            gradients.front().fill_(std::numeric_limits<float>::infinity());
          const auto found_inf = scaler.check_and_unscale_gradients_(
              gradients, optimizer.parameters().front().device());
          const auto snapshot = metrics.complete_step(found_inf, k, (attempt + 1) * k, distributed);
          counts.finalize_attempt();
          reducer.finalize_attempt();
          static_cast<void>(expected_scaler.check_and_unscale_(expected_optimizer));
          for (std::size_t p = 0; p < optimizer.parameters().size(); ++p)
            require(optimizer.parameters()[p].grad().defined() ==
                        expected_optimizer.parameters()[p].grad().defined(),
                    "global unused-gradient projection differs");
          const bool skipped = attempt == 1;
          require(snapshot.loss_finite && snapshot.gradients_finite == !skipped,
                  "global overflow decision differs");
          epoch_loss += attempt_loss;
          require(std::abs(snapshot.loss_sum - epoch_loss) < 2e-5,
                  "global live epoch numerator differs");
          require(std::abs(snapshot.step_loss - attempt_loss / static_cast<double>(k)) < 2e-5,
                  "global live attempt mean differs");
          require(
              metrics.epoch_average() == snapshot.loss_sum / static_cast<double>((attempt + 1) * k),
              "settled epoch mean differs from live state");
          require(metrics.state().scalar_means() == snapshot.scalars,
                  "settled epoch scalar means differ from the live snapshot");
          require(snapshot.scalars.class_error &&
                      std::abs(*snapshot.scalars.class_error -
                               epoch_class_error / static_cast<double>((attempt + 1) * k)) < 2e-5,
                  "matched-class sufficient statistics differ");
          require(snapshot.scalars.cardinality_error &&
                      std::abs(*snapshot.scalars.cardinality_error -
                               epoch_cardinality / static_cast<double>((attempt + 1) * k)) < 2e-5,
                  "global image/cardinality statistics differ");
          if (!skipped) {
            optimizer.clip_grad_norm_(.1);
            expected_optimizer.clip_grad_norm_(.1);
          }
          scaler.step(optimizer, skipped);
          expected_scaler.step(expected_optimizer, skipped);
          scaler.update(skipped);
          expected_scaler.update(skipped);
          ema.update();
          expected_ema.update();
          optimizer.zero_grad(false);
          optimizer.zero_grad(true);
          expected_optimizer.zero_grad(true);
          schedule.prepare_attempt();
          schedule.finish_attempt(!skipped);
          require(scaler.current_scale() == expected_scaler.current_scale() &&
                      scaler.growth_tracker() == expected_scaler.growth_tracker(),
                  "rank scaler clocks differ");
          require(ema.completed_updates() == static_cast<std::int64_t>(attempt + 1),
                  "overflow did not consume EMA attempt");
          require(schedule.state().consumed_attempts == attempt + 1 &&
                      schedule.state().successful_updates == attempt + 1 - (attempt >= 1),
                  "attempt/success clocks differ");
          require(checked_training_product(schedule.state().consumed_microbatches, batch) ==
                      (attempt + 1) * k * batch,
                  "global processed images were counted per rank");
          require(checked_training_product(schedule.state().successful_updates,
                                           facts.effective_batch_per_model) ==
                      (attempt + 1 - (attempt >= 1)) * k * batch,
                  "overflow changed successful-update image count");
          for (std::size_t p = 0; p < optimizer.eligible_parameters().size(); ++p) {
            equal(optimizer.eligible_parameters()[p], expected_optimizer.eligible_parameters()[p],
                  "optimizer trajectory differs from global reference");
            equal(ema.shadow_params()[p], expected_ema.shadow_params()[p],
                  "EMA trajectory differs from global reference");
          }
          auto moments = optimizer_checkpoint(optimizer);
          auto expected_moments = optimizer_checkpoint(expected_optimizer);
          compare_trajectory_archive(expected_moments, moments);
        }
        require(std::abs(metrics.epoch_average() - epoch_loss / static_cast<double>(4 * k)) < 2e-5,
                "final temporal mean differs");
        const auto options = working.begin()->value().options().requires_grad(false);
        // MatchFree has no Hungarian statistics. Empty rank slices still take part
        // in every collective without manufacturing class/cardinality availability.
        metrics.reset_epoch();
        metrics.begin_attempt(k);
        for (std::size_t micro = 0; micro < k; ++micro) {
          if (!slice.count) {
            metrics.accumulate_empty();
            continue;
          }
          const auto loss = torch::full({}, static_cast<double>(slice.count), options);
          TrainingScalarPacket::Tensors scalars;
          TrainingScalarPacket::set<^^TrainingScalars::total>(scalars, loss);
          metrics.accumulate(loss, loss, loss, scalars);
        }
        const auto absent = metrics.complete_step(torch::zeros({}, options), k, k, distributed);
        require(!absent.scalars.class_error && !absent.scalars.cardinality_error &&
                    !absent.scalars.mask_ce,
                "absent MatchFree statistics acquired fabricated values");
        require(absent.scalars.total == static_cast<double>(batch) &&
                    metrics.epoch_average() == static_cast<double>(batch),
                "absent statistics changed available loss means");
        const auto absent_prefix = metrics.state();
        metrics.restore_epoch(absent_prefix);
        require(metrics.state().scalar_means() == absent.scalars &&
                    metrics.epoch_average() == static_cast<double>(batch),
                "Resume changed optional statistics availability");
        // A nonfinite constant leaves its gradients finite, and must still fail
        // every rank rather than becoming a recoverable overflow skip.
        metrics.begin_attempt(1);
        const auto loss = working["transformer.decoder.linear.weight"].sum() +
                          (distributed.rank == distributed.world_size - 1
                               ? std::numeric_limits<double>::quiet_NaN()
                               : 0.0);
        const auto finite_gradient =
            TrainingStep(1, 1, false, at::kFloat)
                .gradients(loss, {working["transformer.decoder.linear.weight"]});
        require(torch::isfinite(finite_gradient[0]).all().item<bool>(),
                "constant nonfinite loss fixture changed derivatives");
        metrics.accumulate(loss, loss, loss, {});
        const auto control =
            metrics.complete_step(torch::zeros({}, loss.options()), 1, 1, distributed);
        require(!control.loss_finite && control.gradients_finite,
                "nonfinite constant loss was not globally rejected");
        TrainLaneResult contribution;
        contribution.loss_terms.main[CriterionTerm::classification] = loss.detach();
        TrainingLossReport failure_report;
        failure_report.accumulate(std::move(contribution.loss_terms));
        // A later healthy contribution must not erase the earlier cause, and
        // neither contribution may keep its autograd graph alive in the report.
        CriterionResult healthy;
        healthy.main[CriterionTerm::classification] =
            torch::zeros({}, loss.options().requires_grad(false));
        failure_report.accumulate(std::move(healthy));
        const auto message = std::string(
            failure_report.failure(optimizer.parameters(), optimizer.parameter_names()).what());
        require(message.find(
                    "non-finite RF-DETR loss or gradients encountered during native training") !=
                    std::string::npos,
                "training loss failure message changed");
        if (distributed.rank == distributed.world_size - 1) {
          require(message.find("nonfinite_losses=[loss_ce=nan]") != std::string::npos,
                  "training failure lost its nonfinite criterion identity/value");
        }
      }
}

namespace {
void exercise_mixed_metric_rows(const DistributedContext& distributed, int device,
                                TrainingMetricHandoff& metrics, const torch::Tensor& finite) {
  // Two logical draws of four images. One is wholly on rank zero and the
  // other is split across ranks. Reverse their positions in the same wave.
  struct Slice {
    int matched, errors, cardinality, images;
  };

  constexpr Slice whole{5, 100, 4, 4}, left{1, 100, 2, 2}, right{3, 0, 10, 2};
  const auto local = [&](bool split) -> Slice {
    if (distributed.rank == 0)
      return split ? left : whole;
    if (distributed.rank == 1 && split)
      return right;
    return {};
  };
  auto counts = std::make_shared<TrainingTargetCounts>(2, 2, device, distributed);
  for (bool reverse : {false, true}) {
    metrics.reset_epoch();
    metrics.begin_attempt(2);
    counts->begin_attempt();
    ParallelTrainingWave<Slice> wave(2, counts);
    for (std::size_t lane = 0; lane < 2; ++lane) {
      const auto slice = local((lane == 1) != reverse);
      if (slice.images == 0) {
        wave.add_empty();
        continue;
      }
      counts->publish(lane, slice.matched);
      wave.add(std::async(std::launch::deferred, [slice] { return slice; }));
    }
    wave.settle([&](const std::optional<Slice>& slice) {
      if (slice)
        accumulate_slice(metrics, finite, slice->matched, slice->errors, slice->cardinality,
                         slice->images);
      else
        metrics.accumulate_empty();
    });
    counts->finish_attempt();
    const auto snapshot = metrics.complete_step(finite, 2, 2, distributed);
    counts->finalize_attempt();
    // Serial per-draw means, independent of wave order and rank ownership.
    require(snapshot.scalars.class_error == (100. / 5 + 100. / 4) / 2,
            "mixed slices changed the logical draw class error");
    require(snapshot.scalars.cardinality_error == (4. / 4 + 12. / 4) / 2,
            "mixed slices changed the logical draw cardinality error");
  }
}
}  // namespace

void exercise_target_count_handoff(const DistributedContext& distributed, int device) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  // CLEANUP-IGNORE: Three pooled streams have distinct count, metric, consumer, and handoff roles whose guard lifetimes remain local.
  const auto count_stream = tc::getStreamFromPool(false, tc::checked_device_index(device));
  const auto metric_stream = tc::getStreamFromPool(false, tc::checked_device_index(device));
  const auto consumer = tc::getStreamFromPool(false, tc::checked_device_index(device));
  constexpr std::size_t k = 5;
  const std::size_t capacity = distributed.rank == 0 ? 2 : 1;
  tc::TorchCudaStreamGuard count_guard(count_stream);
  TrainingTargetCounts counts(capacity, k, device, distributed);
  tc::TorchCudaStreamGuard metric_guard(metric_stream);
  TrainingMetricHandoff metrics(device);
  const auto finite = torch::zeros({}, torch::TensorOptions().device(tc::cuda_device(device)));
  for (std::size_t attempt = 0; attempt < 3; ++attempt) {
    counts.begin_attempt();
    metrics.begin_attempt(k);
    std::array<torch::Tensor, k> values;
    for (std::size_t start = 0; start < k; start += capacity) {
      const auto slots = std::min(capacity, k - start);
      counts.begin_wave(slots);
      for (std::size_t lane = 0; lane < slots; ++lane)
        counts.publish(lane,
                       distributed.rank == 0 ? 16777217 + 2 * (attempt * k + start + lane) : 0);
      counts.resolve();
      for (std::size_t lane = 0; lane < slots; ++lane) {
        // Rank one contributes counts without a loss, conversion or gradient path.
        if (distributed.rank == 0)
          values[start + lane] = counts.consume(lane, consumer.stream()).target_count;
        metrics.accumulate_empty();
      }
      counts.end_wave();
    }
    counts.finish_attempt();
    const auto snapshot =
        metrics.complete_step(finite, k, (attempt + 1) * k, distributed,
                              attempt == 1 && distributed.rank == distributed.world_size - 1);
    counts.finalize_attempt();
    require(snapshot.stop_requested == (attempt == 1),
            "attempt cancellation did not reach every rank or leaked into the next turn");
    require(snapshot.loss_finite && snapshot.gradients_finite && snapshot.step_loss == 0,
            "empty count handoff changed numerical controls");
    if (distributed.rank == 0)
      for (std::size_t micro = 0; micro < k; ++micro)
        require(
            values[micro].item<float>() == static_cast<float>(16777217 + 2 * (attempt * k + micro)),
            "cross-stream count handoff changed scalar SUM or conversion");
  }
  if (distributed.world_size > 1)
    exercise_mixed_metric_rows(distributed, device, metrics, finite);
}

namespace {
// Keep the expected SUM extent independent of the handoff's private layout.
consteval std::int64_t expected_metric_elements(std::size_t rows) {
  constexpr std::size_t controls = 3, losses = 3;
  return static_cast<std::int64_t>(controls + losses + 2 * TrainingScalarPacket::size +
                                   rows * DetectionStatisticsPacket::size);
}
enum class CollectiveOutcome {
  Success,
  SubmitThrow,
  WaitFalse,
  WaitThrow
};
using mmltk::testsupport::TestGate;
constexpr auto kCollectiveWait = std::chrono::seconds{20};

struct CollectiveFacts final {
  int reductions = 0, broadcasts = 0, stream_joins = 0, completion_waits = 0, live_work = 0,
      aborts = 0;
  int observer_joins = 0;
  std::optional<CollectiveOutcome> observer_outcome;
  std::set<const void*> broadcast_storage;
  std::set<const void*> reduction_storage;
  std::vector<std::pair<at::ScalarType, std::int64_t>> reduction_shapes;
};

class FixtureCollectiveWork final : public c10d::Work {
public:
  FixtureCollectiveWork(std::shared_ptr<CollectiveFacts> facts, CollectiveOutcome outcome,
                        tc::TorchCudaStream stream, tc::TorchCudaStream launch)
      : c10d::Work(0, c10d::OpType::ALLREDUCE),
        facts_(std::move(facts)),
        outcome_(outcome),
        launch_(launch) {
    ++facts_->live_work;
    completed_.record(stream);
  }

  ~FixtureCollectiveWork() override { --facts_->live_work; }

  bool wait(std::chrono::milliseconds timeout = kNoTimeout) override {
    auto outcome = outcome_;
    if (timeout == kNoTimeout) {
      ++facts_->stream_joins;
      // Identify the optional wait by its stream, independently of call order.
      if (tc::getCurrentCUDAStream(completed_.device_index()) != launch_) {
        ++facts_->observer_joins;
        outcome = facts_->observer_outcome.value_or(outcome_);
      }
    } else {
      ++facts_->completion_waits;
    }
    if (outcome == CollectiveOutcome::WaitThrow)
      throw std::runtime_error("injected collective wait exception");
    if (outcome == CollectiveOutcome::WaitFalse)
      return false;
    if (timeout == kNoTimeout)
      completed_.block(tc::getCurrentCUDAStream(completed_.device_index()));
    else
      completed_.synchronize();
    return true;
  }

private:
  std::shared_ptr<CollectiveFacts> facts_;
  CollectiveOutcome outcome_;
  tc::TorchCudaStream launch_;
  at::cuda::CUDAEvent completed_;
};

class FixtureCollectiveBackend final : public c10d::Backend {
public:
  FixtureCollectiveBackend(int device, CollectiveOutcome outcome,
                           std::shared_ptr<CollectiveFacts> facts,
                           std::shared_ptr<TestGate> gate = {}, int successful_submissions = 0)
      : c10d::Backend(0, 2),
        stream_(tc::getStreamFromPool(false, tc::checked_device_index(device))),
        outcome_(outcome),
        facts_(std::move(facts)),
        gate_(std::move(gate)),
        successful_submissions_(successful_submissions) {}

  const std::string getBackendName() const override { return "training-custody-fixture"; }

  c10::intrusive_ptr<c10d::Work> allreduce(std::vector<at::Tensor>& tensors,
                                           const c10d::AllreduceOptions& = {}) override {
    ++facts_->reductions;
    facts_->reduction_storage.insert(tensors.front().const_data_ptr());
    facts_->reduction_shapes.emplace_back(tensors.front().scalar_type(), tensors.front().numel());
    return queue(tensors, 1);
  }

  c10::intrusive_ptr<c10d::Work> broadcast(std::vector<at::Tensor>& tensors,
                                           const c10d::BroadcastOptions& = {}) override {
    ++facts_->broadcasts;
    facts_->broadcast_storage.insert(tensors.front().const_data_ptr());
    return queue(tensors, 0);
  }

  void abort() override { ++facts_->aborts; }

  void release() {
    if (gate_)
      gate_->Release();
    stream_.synchronize();
  }

private:
  c10::intrusive_ptr<c10d::Work> queue(std::vector<at::Tensor>& tensors, int increment) {
    at::cuda::CUDAEvent produced;
    const auto launch = tc::getCurrentCUDAStream(stream_.device_index());
    produced.record(launch);
    produced.block(stream_);
    tc::TorchCudaStreamGuard guard(stream_);
    torch::NoGradGuard no_grad;
    if (gate_ && !prepared_) {
      // CUDA may synchronize the context while loading an unseen Torch kernel.
      // Prepare this exact operation before holding the stream; the tested write
      // still remains behind the callback and retains its real device custody.
      auto scratch = torch::zeros_like(tensors.front());
      scratch.add_(increment);
      stream_.synchronize();
      prepared_ = true;
    }
    if (gate_)
      require(mmltk::testsupport::launch_test_gate(stream_.stream(), *gate_) == cudaSuccess,
              "could not hold collective device work");
    tensors.front().add_(increment);
    const auto outcome = facts_->reductions + facts_->broadcasts <= successful_submissions_
                             ? CollectiveOutcome::Success
                             : outcome_;
    if (outcome == CollectiveOutcome::SubmitThrow)
      throw std::runtime_error("injected collective exception after queue");
    return c10::make_intrusive<FixtureCollectiveWork>(facts_, outcome, stream_, launch);
  }

  tc::TorchCudaStream stream_;
  CollectiveOutcome outcome_;
  std::shared_ptr<CollectiveFacts> facts_;
  std::shared_ptr<TestGate> gate_;
  int successful_submissions_;
  bool prepared_ = false;
};

struct CollectiveFixture final {
  CollectiveFixture(int device, CollectiveOutcome outcome, bool held = false,
                    int successful_submissions = 0)
      : gate(held ? std::make_shared<TestGate>("collective device work") : nullptr),
        backend(c10::make_intrusive<FixtureCollectiveBackend>(device, outcome, facts, gate,
                                                              successful_submissions)),
        group(TrainingDistributedTestAccess::backend(backend, 0, device)) {}

  std::shared_ptr<CollectiveFacts> facts = std::make_shared<CollectiveFacts>();
  std::shared_ptr<TestGate> gate;
  c10::intrusive_ptr<FixtureCollectiveBackend> backend;
  DistributedContext group;
};

class CollectiveRelease final {
public:
  explicit CollectiveRelease(FixtureCollectiveBackend& backend) : backend_(backend) {}

  ~CollectiveRelease() {
    try {
      finish();
    } catch (...) {
    }
  }

  void finish() {
    if (!finished_) {
      backend_.release();
      finished_ = true;
    }
  }

private:
  FixtureCollectiveBackend& backend_;
  bool finished_ = false;
};

class HeldCudaStream final {
public:
  explicit HeldCudaStream(tc::TorchCudaStream stream) : stream_(stream) {
    require(mmltk::testsupport::launch_test_gate(stream_.stream(), gate_) == cudaSuccess,
            "could not delay CUDA stream consumption");
  }

  ~HeldCudaStream() {
    release();
    try {
      stream_.synchronize();
    } catch (...) {
    }
  }

  void release() { gate_.Release(); }

  bool await() { return gate_.WaitEntered(kCollectiveWait); }

private:
  tc::TorchCudaStream stream_;
  TestGate gate_{"CUDA stream consumption"};
};

class CancelCollectiveWork final : public c10d::Work {
public:
  CancelCollectiveWork(c10::intrusive_ptr<c10d::Work> work, c10::intrusive_ptr<c10d::Store> store)
      : c10d::Work(1, c10d::OpType::ALLREDUCE), work_(std::move(work)), store_(std::move(store)) {}

  bool wait(std::chrono::milliseconds = kNoTimeout) override {
    // The real NCCL Work exists but has no rank-zero counterpart. Coordinate
    // cancellation while that exact submission remains physically in flight.
    store_->set("custody-submitted", std::vector<std::uint8_t>{1});
    static_cast<void>(store_->get("custody-cancel"));
    throw std::runtime_error("peer training cancellation");
  }

private:
  c10::intrusive_ptr<c10d::Work> work_;
  c10::intrusive_ptr<c10d::Store> store_;
};

class CancelCollectiveBackend final : public c10d::Backend {
public:
  CancelCollectiveBackend(c10::intrusive_ptr<c10d::Backend> backend,
                          c10::intrusive_ptr<c10d::Store> store)
      : c10d::Backend(1, 2), backend_(std::move(backend)), store_(std::move(store)) {}

  const std::string getBackendName() const override { return "cancel-real-training-collective"; }

  c10::intrusive_ptr<c10d::Work> allreduce(std::vector<at::Tensor>& tensors,
                                           const c10d::AllreduceOptions& options = {}) override {
    return c10::make_intrusive<CancelCollectiveWork>(backend_->allreduce(tensors, options), store_);
  }

  c10::intrusive_ptr<c10d::Work> broadcast(std::vector<at::Tensor>& tensors,
                                           const c10d::BroadcastOptions& options = {}) override {
    return c10::make_intrusive<CancelCollectiveWork>(backend_->broadcast(tensors, options), store_);
  }

  void abort() override { backend_->abort(); }

private:
  c10::intrusive_ptr<c10d::Backend> backend_;
  c10::intrusive_ptr<c10d::Store> store_;
};
}  // namespace

void exercise_collective_custody(int device) {
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(device));
  const auto options =
      torch::TensorOptions().device(tc::cuda_device(device)).dtype(torch::kFloat32);
  // CLEANUP-IGNORE: All-reduce and broadcast share the fixture and weak custody probe; their device operations and retirement assertions are independent.
  const auto failed_reduction = [&](CollectiveOutcome outcome,
                                    std::optional<CollectiveOutcome> observer) {
    auto [facts, gate, backend, group] = CollectiveFixture(device, outcome, true);
    facts->observer_outcome = observer;
    const auto transport = TrainingDistributedTestAccess::custody(group);
    auto tensor = torch::ones({4}, options);
    std::string failure;
    {
      TrainingCollectiveWork work(device);
      CollectiveRelease release(*backend);
      std::optional<detail::TrainingPublicationTiming> timing;
      try {
        work.join(work.all_reduce(group, tensor, observer ? &timing.emplace() : nullptr));
      } catch (const std::exception& error) {
        failure = error.what();
      }
      require(gate->WaitEntered(kCollectiveWait),
              "collective fixture did not reach real in-flight device work");
      const bool submitted = outcome != CollectiveOutcome::SubmitThrow;
      require(facts->observer_joins == (observer && submitted) &&
                  facts->stream_joins - facts->observer_joins == submitted,
              "failure skipped the ordinary join");
      if (submitted && timing)
        require(timing->recorded == (observer == CollectiveOutcome::Success),
                "observer result did not match the injected wait");
      require(!failure.empty() && work.uncertain() && work.retire() != cudaSuccess,
              "failed collective falsely proved physical completion");
      require(tensor.use_count() > 1, "failed collective lost its tensor before retirement");
      require(facts->aborts == 1, "collective failure did not abort exactly once");
      distributed_abort(group);
      require(facts->aborts == 1, "peer cancellation repeated the initiating abort");
      release.finish();
    }
    group = {};
    require(!transport.expired() && tensor.use_count() > 1,
            "unproved collective reclaimed transport or tensor custody");
    require(facts->live_work == (outcome == CollectiveOutcome::SubmitThrow ? 0 : 1),
            "unproved collective released its returned Work");
  };
  for (const auto outcome : {CollectiveOutcome::SubmitThrow, CollectiveOutcome::WaitFalse,
                             CollectiveOutcome::WaitThrow}) {
    failed_reduction(outcome, std::nullopt);
    failed_reduction(outcome, outcome);
    if (outcome != CollectiveOutcome::SubmitThrow)
      failed_reduction(outcome, CollectiveOutcome::Success);
  }
  // A checked join is asynchronous: retained tensors stay live until the
  // explicit drained boundary, then slots, Work and events can be reused.
  {
    auto [facts, gate, backend, group] =
        CollectiveFixture(device, CollectiveOutcome::Success, true);
    auto tensor = torch::ones({4}, options);
    TrainingCollectiveWork work(device);
    CollectiveRelease release(*backend);
    for (int attempt = 0; attempt < 4; ++attempt) {
      std::optional<detail::TrainingPublicationTiming> timing;
      const bool measured = attempt % 2;
      const int before = facts->stream_joins;
      work.join(work.all_reduce(group, tensor, measured ? &timing.emplace() : nullptr));
      require(facts->stream_joins == before + 1 + measured,
              "measurement replaced the ordinary backend join");
      work.record_completion();
      require(gate->WaitEntered(kCollectiveWait),
              "joined collective fixture never entered its device hold");
      require(tensor.use_count() > 1 && facts->live_work == 1,
              "stream join prematurely released collective storage");
      if (attempt == 0)
        require(!work.release_completed(),
                "in-flight collective was reclaimed by a nonblocking completion check");
      release.finish();
      tc::getCurrentCUDAStream(tc::checked_device_index(device)).synchronize();
      require(work.release_completed(),
              "later stream completion did not reclaim the collective without another wait");
      require(tensor.use_count() == 1 && facts->live_work == 0,
              "settled collective failed to reclaim its bounded slot");
      if (timing) {
        require(timing->recorded, "lost observation");
        timing->end.synchronize();
      }
    }
    require(tensor.eq(5).all().item<bool>(),
            "delayed device writes did not settle before collective reuse");
  }
  // The reducer returns while the launch stream is deliberately held. Its two
  // Work handles survive the metric's single collective and are reclaimed only
  // after the shared physical handoff. The timeout is a deadlock watchdog.
  for (const auto observer :
       {CollectiveOutcome::Success, CollectiveOutcome::WaitFalse, CollectiveOutcome::WaitThrow}) {
    auto [facts, gate, backend, group] = CollectiveFixture(device, CollectiveOutcome::Success);
    facts->observer_outcome = observer;
    const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
    auto parameter = torch::ones({4}, options).set_requires_grad(true);
    TrainingGradientReducer reducer(group, device, launch, {"parameter"}, {parameter},
                                    {{parameter}});
    TrainingMetricHandoff metrics(device);
    const auto found_inf = torch::zeros({}, options);
    for (int attempt = 0; attempt < 2; ++attempt) {
      TrainingRunObservation observation;
      reducer.begin_attempt(1, attempt ? &observation : nullptr);
      reducer.enable_gradient_launch_after_counts();
      metrics.begin_attempt(1);
      metrics.accumulate_empty();
      reducer.arm(0);
      static_cast<void>(
          TrainingStep(1, 1, false, at::kFloat).gradients(parameter.square().sum(), {parameter}));
      reducer.collect(0);
      if (attempt == 0) {
        static_cast<void>(reducer.finish_attempt());
      } else {
        HeldCudaStream held(launch);
        require(held.await(), "reducer launch stream did not reach the deliberate hold");
        auto handoff = mmltk::testsupport::launch_async([&] {
          tc::TorchCudaDeviceGuard worker(tc::checked_device_index(device));
          tc::TorchCudaStreamGuard stream(launch);
          static_cast<void>(reducer.finish_attempt());
          bool rejected = false;
          try {
            reducer.finalize_attempt();
          } catch (const std::logic_error&) {
            rejected = true;
          }
          require(rejected, "pending usage readback was projected before physical completion");
        });
        const bool returned =
            handoff.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
        held.release();
        handoff.get();
        require(returned, "reducer device handoff waited on host completion");
      }
      require(!parameter.grad().defined() && facts->live_work == 2,
              "reducer published usage or retired Work before the metric handoff");
      require(facts->reductions == 3 * attempt + 2,
              "reducer changed its canonical bucket/usage collective count");
      static_cast<void>(metrics.complete_step(found_inf, 1, attempt + 1, group));
      require(facts->reductions == 3 * (attempt + 1) && facts->live_work == 2,
              "metric control/sums/statistics were not one collective");
      reducer.finalize_attempt();
      require(parameter.grad().defined() && facts->live_work == 0,
              "numerical handoff failed to publish usage and reclaim reducer Work");
      const bool missing = attempt && observer != CollectiveOutcome::Success;
      require(facts->observer_joins == attempt &&
                  facts->stream_joins - facts->observer_joins == facts->reductions &&
                  !facts->aborts,
              "optional wait changed the required stream joins or aborted transport");
      require(observation.publication_samples == (attempt && !missing) &&
                  observation.missing_publications == missing,
              "incorrect optional publication accounting");
    }
    constexpr auto metric_elements = expected_metric_elements(1);
    const std::vector<std::pair<at::ScalarType, std::int64_t>> expected_shapes{
      {at::kFloat, 4}, {at::kInt, 1}, {at::kFloat, metric_elements},
      {at::kFloat, 4}, {at::kInt, 1}, {at::kFloat, metric_elements}};
    require(facts->reduction_shapes == expected_shapes && facts->reduction_storage.size() == 3,
            "packed metric/reducer operations changed dtype, extent, order or persistent storage");
  }
  // K retained scalar collectives span multiple physical waves, including a
  // held conversion and an entirely empty rank on another launch stream. The
  // first pass warms the same Torch kernels and allocation sizes before gates.
  for (const bool distributed : {false, true}) {
    constexpr std::size_t k = 5, capacity = 2;
    auto [facts, gate, backend, group] = CollectiveFixture(device, CollectiveOutcome::Success);
    if (!distributed) {
      group.enabled = false;
      group.world_size = 1;
    }
    // CLEANUP-IGNORE: Three pooled streams have distinct count, metric, consumer, and handoff roles whose guard lifetimes remain local.
    const auto launch = tc::getStreamFromPool(false, tc::checked_device_index(device));
    const auto consumer = tc::getStreamFromPool(false, tc::checked_device_index(device));
    const auto handoff = tc::getStreamFromPool(false, tc::checked_device_index(device));
    tc::TorchCudaStreamGuard count_stream(launch);
    TrainingTargetCounts counts(capacity, k, device, group);
    tc::TorchCudaStreamGuard handoff_stream(handoff);
    TrainingMetricHandoff metrics(device);
    const auto finite = torch::zeros({}, options);
    for (int attempt = 0; attempt < 3; ++attempt) {
      std::array<torch::Tensor, k> values;
      counts.begin_attempt();
      metrics.begin_attempt(k);
      for (std::size_t micro = 0; micro < k; ++micro)
        metrics.accumulate_empty();
      std::optional<HeldCudaStream> held;
      if (attempt) {
        held.emplace(attempt == 1 ? consumer : launch);
        require(held->await(), "count attempt did not enter its CUDA gate");
      }
      auto queued = mmltk::testsupport::launch_async([&] {
        tc::TorchCudaStreamGuard worker(handoff);
        for (std::size_t start = 0; start < k; start += capacity) {
          const auto slots = std::min(capacity, k - start);
          counts.begin_wave(slots);
          for (std::size_t lane = 0; lane < slots; ++lane)
            counts.publish(lane, 16777217 + 2 * (start + lane));
          counts.resolve();
          counts.resolve();
          if (attempt != 2)
            for (std::size_t lane = 0; lane < slots; ++lane)
              values[start + lane] = counts.consume(lane, consumer.stream()).target_count;
          counts.end_wave();
        }
        counts.finish_attempt();
      });
      // This timeout is solely a deadlock watchdog. Assertions below observe
      // actual gated device work and owned Work handles, with no throughput target.
      const bool returned = queued.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
      if (!returned && held)
        held->release();
      queued.get();
      require(returned, "count wave admission or attempt handoff waited for physical completion");
      const auto retained = distributed ? static_cast<int>(k) : 0;
      require(facts->live_work == retained,
              "count waves reclaimed Work early or exceeded K retained slots");
      require(facts->reductions ==
                  (distributed ? attempt * static_cast<int>(k + 1) + static_cast<int>(k) : 0),
              "count waves changed scalar collective admission/order");
      if (held) {
        bool premature = false;
        try {
          counts.finalize_attempt();
        } catch (const std::logic_error&) {
          premature = true;
        }
        require(premature && facts->live_work == retained,
                "pending count work was reclaimed before the numerical boundary");
        held->release();
      }
      static_cast<void>(metrics.complete_step(finite, k, (attempt + 1) * k, group));
      require(facts->live_work == retained,
              "metric handoff changed count ownership before explicit finalization");
      counts.finalize_attempt();
      require(facts->live_work == 0, "metric completion did not reclaim retained count Work");
      if (attempt != 2)
        for (std::size_t micro = 0; micro < k; ++micro)
          require(values[micro].item<float>() ==
                      static_cast<float>(16777217 + 2 * micro + (distributed ? 1 : 0)),
                  "count scalar overwrite or FP32-before-SUM changed normalization");
    }
    require(facts->stream_joins == facts->reductions && facts->aborts == 0,
            "successful count attempts changed stream joins or aborted transport");
    require(facts->completion_waits == (distributed ? 3 : 0),
            "count waves introduced blocking waits before the three metric boundaries");
    require(facts->reduction_storage.size() == (distributed ? capacity + 1 : 0),
            "count/metric storage grew across waves or attempts");
    if (distributed) {
      constexpr auto metric_elements = expected_metric_elements(k);
      for (std::size_t operation = 0; operation < facts->reduction_shapes.size(); ++operation) {
        const auto expected = operation % (k + 1) == k ? std::pair{at::kFloat, metric_elements}
                                                       : std::pair{at::kLong, std::int64_t{1}};
        require(facts->reduction_shapes[operation] == expected,
                "retained count attempts changed collective dtype, shape or order");
      }
    }
  }
  // Count publication preserves the first useful cause and drains waiting
  // futures after submit/wait failure, including an already-admitted wave.
  for (const auto outcome :
       {CollectiveOutcome::SubmitThrow, CollectiveOutcome::WaitFalse, CollectiveOutcome::WaitThrow})
    for (const int completed_wave : {0, 2}) {
      auto [facts, gate, backend, group] = CollectiveFixture(device, outcome, true, completed_wave);
      TrainingTargetCounts counts(2, 4, device, group);
      counts.begin_attempt();
      counts.begin_wave(2);
      CollectiveRelease release(*backend);
      const auto custody = TrainingDistributedTestAccess::custody(counts);
      if (completed_wave) {
        counts.publish(0, 0);
        counts.publish(1, 1);
        counts.resolve();
        counts.end_wave();
        counts.begin_wave(2);
      }
      const std::string expected =
          outcome == CollectiveOutcome::SubmitThrow ? "injected collective exception after queue"
          : outcome == CollectiveOutcome::WaitFalse ? "training collective wait returned false"
                                                    : "injected collective wait exception";
      std::string first;
      std::array<std::future<std::string>, 2> waiters;
      try {
        for (std::size_t i = 0; i < waiters.size(); ++i)
          waiters[i] = mmltk::testsupport::launch_async([&, i] {
            tc::TorchCudaDeviceGuard worker(tc::checked_device_index(device));
            try {
              static_cast<void>(counts.consume(
                  i, tc::getCurrentCUDAStream(tc::checked_device_index(device)).stream()));
            } catch (const std::exception& error) {
              return std::string(error.what());
            }
            return std::string{};
          });
        counts.publish(0, 1);
        counts.publish(1, 2);
        try {
          counts.resolve();
        } catch (const std::exception& error) {
          if (error.what() != expected)
            throw;
          first = error.what();
        }
        require(!first.empty(), "count resolution unexpectedly succeeded");
        for (auto& waiter : waiters)
          require(mmltk::testsupport::await_test_future(waiter, "target count consumer",
                                                        kCollectiveWait) == first,
                  "count waiters lost the initiating failure");
      } catch (...) {
        // A partially launched wave must wake its consumers before any future joins.
        counts.fail(std::current_exception());
        gate->Release();
        throw;
      }
      require(gate->WaitEntered(kCollectiveWait),
              "count failure did not retain in-flight device work");
      require(
          facts->live_work == completed_wave + (outcome == CollectiveOutcome::SubmitThrow ? 0 : 1),
          "count failure lost previously submitted Work");
      counts.fail(std::make_exception_ptr(std::runtime_error("secondary count cancellation")));
      bool sealed = false;
      try {
        counts.begin_attempt();
      } catch (const std::exception& error) {
        sealed = error.what() == first;
      }
      require(sealed && facts->aborts == 1,
              "count failure reopened admission or replaced the first cause");
      release.finish();
      TrainingDistributedTestAccess::retire(counts);
      require(TrainingDistributedTestAccess::terminal(counts) && !custody.expired(),
              "unjoined count custody was released");
    }
  // The entire metric owner contains both its device inventory and pinned host
  // destination. A failed collective cannot leave only an event shell alive.
  for (const auto outcome : {CollectiveOutcome::SubmitThrow, CollectiveOutcome::WaitFalse,
                             CollectiveOutcome::WaitThrow}) {
    auto [facts, gate, backend, group] = CollectiveFixture(device, outcome, true);
    TrainingMetricHandoff metrics(device);
    metrics.begin_attempt(1);
    metrics.accumulate_empty();
    CollectiveRelease release(*backend);
    const auto custody = TrainingDistributedTestAccess::custody(metrics);
    bool failed = false;
    try {
      static_cast<void>(metrics.complete_step(torch::zeros({}, options), 1, 1, group));
    } catch (...) {
      failed = true;
    }
    require(gate->WaitEntered(kCollectiveWait),
            "metric failure did not retain in-flight device work");
    release.finish();
    TrainingDistributedTestAccess::retire(metrics);
    require(failed && TrainingDistributedTestAccess::terminal(metrics) && !custody.expired(),
            "uncertain metric device/pinned custody was released");
  }
  for (const auto outcome : {CollectiveOutcome::SubmitThrow, CollectiveOutcome::WaitFalse,
                             CollectiveOutcome::WaitThrow}) {
    auto [facts, gate, backend, group] = CollectiveFixture(device, outcome, true);
    const auto transport = TrainingDistributedTestAccess::custody(group);
    std::vector<torch::Tensor> tensors;
    for (int i = 0; i < 4; ++i)
      tensors.push_back(torch::full({4}, i, options));
    CollectiveRelease release(*backend);
    bool failed = false;
    try {
      broadcast_training_tensors(group, tensors, 64);
    } catch (...) {
      failed = true;
    }
    require(gate->WaitEntered(kCollectiveWait),
            "broadcast failure did not reach in-flight device work");
    group = {};
    require(failed && !transport.expired(), "failed coalesced submission lost its transport");
    for (const auto& tensor : tensors)
      require(tensor.use_count() > 1, "failed coalesced submission lost original tensor custody");
    require(facts->live_work == (outcome == CollectiveOutcome::SubmitThrow ? 0 : 1),
            "failed coalesced submission lost returned Work custody");
    release.finish();
  }
  // Coalescing is observable through the actual broadcast primitive. Eight
  // tensor inventories fit two reusable buffers, not one submission per tensor.
  {
    auto [facts, gate, backend, group] = CollectiveFixture(device, CollectiveOutcome::Success);
    std::vector<torch::Tensor> tensors;
    for (int i = 0; i < 33; ++i)
      tensors.push_back(torch::full({2, 2}, i, options).transpose(0, 1));
    broadcast_training_tensors(group, tensors, 64);
    require(
        facts->broadcasts == 9 && facts->live_work == 0,
        "coalesced initialization submitted one broadcast per tensor or retained completed Work");
    require(facts->broadcast_storage.size() <= 2,
            "coalesced initialization did not reuse its bounded flattened buffers");
    for (std::size_t i = 0; i < tensors.size(); ++i)
      require(tensors[i].stride(0) == 1 &&
                  tensors[i].eq(static_cast<std::int64_t>(i)).all().item<bool>(),
              "coalescing changed original strides or values");
    std::vector<torch::Tensor> ema{torch::ones({2}, options), torch::full({2}, 2, options),
                                   torch::full({2}, 3, options)};
    broadcast_training_tensors(group, ema, 64);
    require(facts->broadcasts == 10,
            "EMA initialization failed to coalesce its parameter inventory");
    std::vector<torch::Tensor> mixed{torch::arange(6, options).reshape({2, 3}).transpose(0, 1),
                                     torch::ones({2}, options),
                                     torch::full({2}, .25, options.dtype(torch::kFloat64)),
                                     torch::full({2}, 7, options.dtype(torch::kInt64))};
    const auto before = mixed.front().clone();
    broadcast_training_tensors(group, mixed, 64);
    require(facts->broadcasts == 13 && torch::equal(mixed.front(), before) &&
                mixed.front().stride(0) == 1 && mixed.back().eq(7).all().item<bool>(),
            "coalesced mixed dtype/stride/integer initialization differs");
    std::vector<torch::Tensor> oversized;
    for (int i = 0; i < 3; ++i)
      oversized.push_back(torch::full({32}, i, options));
    broadcast_training_tensors(group, oversized, 64);
    for (std::size_t i = 0; i < oversized.size(); ++i)
      require(oversized[i].eq(static_cast<std::int64_t>(i)).all().item<bool>(),
              "single-tensor flattened storage aliased a previous model tensor during reuse");
  }
  // Full owners reclaim on settled local paths; repeated count waves preserve
  // a delayed consumer's count-to-float conversion before scalar-slot overwrite.
  {
    DistributedContext local;
    TrainingTargetCounts counts(1, 2, device, local);
    counts.begin_attempt();
    counts.begin_wave(1);
    auto count_owner = TrainingDistributedTestAccess::custody(counts);
    const auto stream = tc::getStreamFromPool(false, tc::checked_device_index(device));
    counts.publish(0, 7);
    counts.resolve();
    // Prepare the conversion kernel before deliberately preventing GPU progress.
    {
      tc::TorchCudaStreamGuard consumer(stream);
      static_cast<void>(torch::ones({}, options.dtype(torch::kInt64)).to(torch::kFloat32));
    }
    stream.synchronize();
    HeldCudaStream delayed(stream);
    torch::Tensor previous;
    {
      tc::TorchCudaStreamGuard consumer(stream);
      previous = counts.consume(0, stream.stream()).target_count;
    }
    require(delayed.await(), "count consumer never entered its CUDA hold");
    counts.end_wave();
    counts.begin_wave(1);
    counts.publish(0, 13);
    counts.resolve();
    counts.end_wave();
    counts.finish_attempt();
    delayed.release();
    stream.synchronize();
    require(previous.item<float>() == 7, "count storage reuse changed an earlier conversion");
    tc::getCurrentCUDAStream(tc::checked_device_index(device)).synchronize();
    counts.finalize_attempt();
    TrainingDistributedTestAccess::retire(counts);
    require(count_owner.expired(), "settled local counts leaked");
    TrainingMetricHandoff metrics(device);
    auto metric_owner = TrainingDistributedTestAccess::custody(metrics);
    metrics.begin_attempt(1);
    metrics.accumulate_empty();
    static_cast<void>(metrics.complete_step(torch::zeros({}, options), 1, 1));
    metrics.restore_epoch({3, 12, 6, 9, {}});
    const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
    std::future<double> mean;
    {
      // Hold actual GPU progress after restoration. Reading the settled mean
      // must return while this stream remains held, without a second readback.
      HeldCudaStream pending(launch);
      const bool entered = pending.await();
      mean = mmltk::testsupport::launch_async([&] {
        tc::TorchCudaDeviceGuard worker(tc::checked_device_index(device));
        tc::TorchCudaStreamGuard stream_guard(launch);
        return metrics.epoch_average();
      });
      const bool completed = mean.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
      pending.release();
      require(entered && completed && mean.get() == 4,
              "settled epoch mean required another GPU handoff");
    }
    TrainingDistributedTestAccess::retire(metrics);
    require(metric_owner.expired(), "settled local metrics leaked");
  }
}

void exercise_collective_cancellation(DistributedContext& group, int device,
                                      std::string_view operation) {
  const auto store = TrainingDistributedTestAccess::store(group);
  if (group.rank == 0) {
    static_cast<void>(store->get("custody-submitted"));
    store->set("custody-cancel", std::vector<std::uint8_t>{1});
    throw std::runtime_error("injected " + std::string(operation) + " cancellation");
  }
  const auto real_backend = TrainingDistributedTestAccess::backend(group);
  group = TrainingDistributedTestAccess::backend(
      c10::make_intrusive<CancelCollectiveBackend>(real_backend, store), group.rank, device);
  const auto transport = TrainingDistributedTestAccess::custody(group);
  std::exception_ptr failure;
  if (operation == "count") {
    TrainingTargetCounts counts(2, 2, device, group);
    counts.begin_attempt();
    counts.begin_wave(2);
    const auto custody = TrainingDistributedTestAccess::custody(counts);
    auto waiting = mmltk::testsupport::launch_async([&] {
      tc::TorchCudaDeviceGuard worker(tc::checked_device_index(device));
      try {
        static_cast<void>(
            counts.consume(1, tc::getCurrentCUDAStream(tc::checked_device_index(device)).stream()));
      } catch (const std::exception& error) {
        return std::string(error.what());
      }
      return std::string{};
    });
    counts.publish(0, 1);
    try {
      counts.resolve();
    } catch (...) {
      failure = std::current_exception();
    }
    require(waiting.get() == "peer training cancellation",
            "in-flight count cancellation did not drain its waiter");
    TrainingDistributedTestAccess::retire(counts);
    require(TrainingDistributedTestAccess::terminal(counts) && !custody.expired(),
            "in-flight NCCL count lost terminal custody");
  } else if (operation == "metric") {
    TrainingMetricHandoff metrics(device);
    metrics.begin_attempt(1);
    metrics.accumulate_empty();
    const auto custody = TrainingDistributedTestAccess::custody(metrics);
    try {
      static_cast<void>(metrics.complete_step(
          torch::zeros({}, torch::TensorOptions().device(tc::cuda_device(device))), 1, 1, group));
    } catch (...) {
      failure = std::current_exception();
    }
    TrainingDistributedTestAccess::retire(metrics);
    require(TrainingDistributedTestAccess::terminal(metrics) && !custody.expired(),
            "in-flight NCCL metric lost full device/pinned custody");
  } else if (operation == "broadcast") {
    std::vector<torch::Tensor> tensors;
    for (int i = 0; i < 8; ++i)
      tensors.push_back(torch::ones({4}, torch::TensorOptions().device(tc::cuda_device(device))));
    try {
      broadcast_training_tensors(group, tensors, 64);
    } catch (...) {
      failure = std::current_exception();
    }
    for (const auto& tensor : tensors)
      require(tensor.use_count() > 1, "in-flight coalesced broadcast lost its tensor inventory");
  } else
    throw std::invalid_argument("unknown collective cancellation fixture");
  const auto rank = group.rank;
  group = {};
  group.rank = rank;
  require(failure != nullptr && !transport.expired(),
          "real collective cancellation failed to retain transport");
  std::fprintf(stderr, "%.*s collective terminal custody verified\n",
               static_cast<int>(operation.size()), operation.data());
  std::rethrow_exception(failure);
}

namespace {
struct PreparedBackwardGate final {
  explicit PreparedBackwardGate(int device) {
    tc::getCurrentCUDAStream(tc::checked_device_index(device)).synchronize();
  }

  ~PreparedBackwardGate() { release(); }

  void release() noexcept {
    if (released)
      return;
    released = true;
    gate.release();
    if (!armed.load())
      try {
        complete.synchronize();
      } catch (...) {
      }
  }

  torch::Tensor hold(const torch::Tensor& gradient) {
    if (!armed.exchange(false))
      return gradient;
    const auto stream = tc::getCurrentCUDAStream(tc::checked_device_index(gradient.get_device()));
    gate.hold(stream.stream());
    // Autograd submits a real derivative after the device gate and returns to
    // the existing worker. It never blocks CPU submission on this test gate.
    auto retained = gradient.clone();
    complete.record(stream);
    return retained;
  }

  mmltk::testsupport::CudaTestGate gate;
  at::cuda::CUDAEvent complete;
  std::atomic<bool> armed{true};
  bool released = false;
};

struct PreparedUploadSignal final {
  std::atomic<bool> delivered{false};
  std::promise<torch::Tensor> uploaded;
  std::binary_semaphore release_worker{0};

  void fail(std::exception_ptr failure) {
    if (!delivered.exchange(true))
      uploaded.set_exception(std::move(failure));
  }
};

std::vector<NormalizedModelStateEntry> host_training_state(TrainingModel& model) {
  auto state = collect_module_state(model.model());
  for (auto& value : state)
    value.tensor = value.tensor.detach().cpu().clone();
  return state;
}

// Permit about one part per million of FP32 rounding. Parameter cancellation
// uses the fixture's clipped SGD path length as its absolute scale; persisted
// identities remain exact. Neither budget is fitted to observed differences.
constexpr double kPreparationRelativeRoundoff = 8.0 * std::numeric_limits<float>::epsilon();
constexpr double kPreparationLossFloor =
    kPreparationRelativeRoundoff * std::numeric_limits<float>::epsilon();

void equal_training_state(const std::vector<NormalizedModelStateEntry>& actual,
                          const std::vector<NormalizedModelStateEntry>& expected,
                          std::string_view transition, double absolute_roundoff) {
  require(actual.size() == expected.size(), "prepared training parameter inventory differs");
  for (std::size_t i = 0; i < actual.size(); ++i) {
    require(actual[i].name == expected[i].name, "prepared training parameter identity differs");
    require(actual[i].tensor.scalar_type() == expected[i].tensor.scalar_type() &&
                actual[i].tensor.sizes() == expected[i].tensor.sizes(),
            "prepared training parameter type or shape differs");
    if (torch::equal(actual[i].tensor, expected[i].tensor))
      continue;
    if (absolute_roundoff > 0 && actual[i].tensor.scalar_type() == torch::kFloat32 &&
        torch::allclose(actual[i].tensor, expected[i].tensor, kPreparationRelativeRoundoff,
                        absolute_roundoff))
      continue;
    std::ostringstream message;
    message.precision(17);
    message << transition
            << " changed the parameter trajectory beyond Float32 rounding: " << actual[i].name
            << ", maximum difference="
            << (actual[i].tensor.to(torch::kFloat64) - expected[i].tensor.to(torch::kFloat64))
                   .abs()
                   .max()
                   .item<double>();
    throw std::runtime_error(message.str());
  }
}
}  // namespace

void exercise_prepared_training(const DistributedContext& distributed, int device,
                                std::string_view preset, bool grouped, const TrainRequest* worker) {
  const int lanes_per_attempt = grouped ? 2 : 1;
  namespace data = mmltk::backend::data;
  const auto* diagnostic = std::getenv("MMLTK_TEST_TRAINING_PREPARATION_TRACE");
  const bool tracing = diagnostic && std::string_view(diagnostic) == "1";
  const auto trace = [&](std::string_view phase, std::size_t step = 0) {
    if (!tracing)
      return;
    const nlohmann::json record{
      {"event", "test.training_preparation"},
      {"phase", phase},
      {"preset", preset.empty() ? "default" : preset},
      {"rank", distributed.rank},
      {"device", device},
      {"step", step},
      {"steady_ns", std::chrono::steady_clock::now().time_since_epoch().count()}};
    std::fprintf(stderr, "%s\n", record.dump().c_str());
  };
  trace("begin");
  const DeterministicConvolution convolution;
  tc::TorchCudaDeviceGuard device_guard(tc::checked_device_index(device));
  const auto launch = tc::getCurrentCUDAStream(tc::checked_device_index(device));
  const std::array batches{static_cast<std::size_t>(distributed.world_size), std::size_t{1}};
  for (std::size_t batch_case = 0; batch_case < (distributed.world_size > 1 ? 2U : 1U);
       ++batch_case) {
    mmltk::testsupport::ScopedTempDir root("prepared-training");
    data::testsupport::FixtureSpec fixture;
    fixture.root_dir = root.path().string();
    auto config = native_config_from_preset(preset.empty() ? model_presets().front()
                                                           : *find_preset_catalog_entry(preset));
    config.resolution = preset.empty() ? 64 : config.patch_size * config.num_windows * 2;
    fixture.width = fixture.height = config.resolution;
    fixture.num_images = static_cast<int>(4 * lanes_per_attempt * batches[batch_case] + 1);
    fixture.background_images = 0;
    fixture.pixel_evidence = true;
    data::testsupport::create_compiled_fixture(fixture, config.has_keypoints());
    const int prefetch = grouped ? 1 : 2;
    auto runtime_config = resolve_runtime_config(4, lanes_per_attempt, prefetch, {}, device);
    RuntimeContext runtime(runtime_config, ObjectiveWorkspaces::Required);
    ScopedRuntimeContext runtime_scope(&runtime);
    auto workers = std::make_shared<mmltk::common::concurrency::WorkerPool>(
        lanes_per_attempt, runtime.lane_cpus(), "preparefixture", 0, &runtime.execution().placement,
        false);
    TrainRequest request = worker ? *worker : TrainRequest{};
    request.batch_size = batches[batch_case];
    request.device_id = device;
    require(request.distributed_worker == distributed.enabled &&
                request.distributed_rank == distributed.rank &&
                request.distributed_world_size == distributed.world_size,
            "training projection differs from prepared fixture group");
    const TrainingBatchPartition partition(request);
    const auto slice = partition.slice(distributed.rank);
    data::DatasetLoader::Config loader_config;
    loader_config.compiled_path = data::testsupport::compiled_bin_path(fixture);
    loader_config.batch_size = std::max<std::uint64_t>(1, slice.count);
    loader_config.prefetch_factor = prefetch;
    loader_config.device_id = device;
    loader_config.execution = runtime.execution();
    auto catalog_loader = std::make_unique<data::DatasetLoader>(loader_config);
    loader_config.source = catalog_loader->compiled_source();
    request.train_compiled_path = loader_config.compiled_path;
    request.val_compiled_path = request.train_compiled_path;
    request.output_dir = root / "training";
    request.weights_path = root / "seeded-native-fixture.pt";
    request.epochs = 1;
    request.lanes = lanes_per_attempt;
    request.grad_accum_steps = 1;
    request.compilation_mode = CompilationMode::kNone;
    request.precision = mmltk::backend::models::rfdetr::ComputePrecision::Float32;
    request.fused_optimizer = request.use_ema = false;
    request.freeze_encoder = true;
    request.recipe.optimizer = TrainOptimizerKind::SGD;
    request.recipe.lr = 1e-4;
    request.recipe.weight_decay = 0;
    request.gpu_augmentation = {.enabled = true,
                                .geometry = {},
                                .resize = {},
                                .color = {},
                                .noise = {},
                                .blur = {},
                                .occlusion = {},
                                .copy_paste_probability = .5F};
    if (preset.empty())
      request.training_supervision.assignment = TrainAssignmentKind::MatchFree;
    request.preset_name = config.preset_name;
    TrainingDataPlan plan(*catalog_loader, request);
    const auto draws = plan.epoch(0, 0);
    const auto initial_draws = *draws->schedule;
    const auto attempt_images = request.batch_size * lanes_per_attempt;
    const auto annotations = catalog_loader->describe_batch(*draws->schedule, 0, request.batch_size,
                                                            slice.begin, slice.count);
    require(!annotations.has_images() && !annotations.owner && !annotations.device_images &&
                annotations.image_custody.expired(),
            "annotation preparation fabricated a raw-image lease");
    config.num_classes = static_cast<int>(catalog_loader->num_classes()) + 1;
    config.num_queries = config.num_select = config.has_keypoints() ? 4 : 2;
    if (preset.empty())
      config.dec_layers = config.group_detr = 1;
    else
      config.group_detr = 2;
    if (config.has_keypoints())
      config.keypoints_per_class =
          native_training_keypoint_counts(*catalog_loader->class_catalog());
    config.training_supervision = request.training_supervision;
    request.num_queries = config.num_queries;
    auto detection = detection_fixture_base(config);
    populate_default_detection_weights(detection);
    std::shared_ptr<PreparedUploadSignal> signal;
    std::atomic<std::size_t> failures{0};
    TrainingPrecision precision;
    std::atomic<bool> inject_overflow{false};
    decltype(&cudaEventRecord) record_consumer = &cudaEventRecord;
    std::function<void(std::exception_ptr)> observe_failure;
    const auto construct = [&](const std::filesystem::path& resume = {},
                               PreparedBackwardGate** backward_gate = nullptr) {
      trace("construct");
      torch::manual_seed(719);
      auto native = std::make_shared<NativeRfDetrModel>(
          config, native_training_class_layout(*catalog_loader->class_catalog()));
      native->initialize_training_supervision(request.seed);
      native->to(tc::cuda_device(device));
      const auto install_backward_hold = [&](NativeRfDetrModel& model) {
        // The first projector produces a late convolution gradient. The gate holds
        // real device work while the worker remains free to submit the next input.
        static_cast<void>(
            model.named_parameters(true)["backbone.0.projector.stages.0.0.cv1.conv.weight"]
                .register_hook([backward_gate, &trace](const torch::Tensor& gradient) {
                  if (!*backward_gate)
                    return gradient;
                  trace("backward_hold_begin", 2);
                  auto retained = (*backward_gate)->hold(gradient);
                  trace("backward_hold_enqueued", 2);
                  return retained;
                }));
      };
      if (backward_gate && !grouped)
        install_backward_hold(*native);
      if (precision.autocast_dtype == at::kHalf)
        static_cast<void>(
            native->named_parameters(true)["backbone.0.projector.stages.0.0.cv1.conv.weight"]
                .register_hook([&](const torch::Tensor& gradient) {
                  return inject_overflow.load()
                             ? torch::full_like(gradient, std::numeric_limits<double>::infinity())
                             : gradient;
                }));
      auto owner = std::make_unique<TrainingModel>(
          request, partition, 0, runtime,
          std::make_unique<data::DatasetLoader>(loader_config, nullptr, record_consumer), native,
          plan, draws, distributed, precision, detection,
          [&](std::uint64_t, std::exception_ptr error) {
            ++failures;
            if (observe_failure)
              observe_failure(error);
            if (signal)
              signal->fail(error);
          });
      if (!resume.empty()) {
        auto state = decode_model_state(resume);
        const auto saved = detail::read_training_continuation(*state.admitted_archive());
        require(saved.has_value(), "prepared training checkpoint lost continuation");
        const auto before = owner->schedule();
        if (!distributed.enabled && grouped) {
          const auto parameter = native->named_parameters(true)["class_embed.bias"].detach();
          const auto original = parameter.clone();
          auto invalid = *saved;
          invalid.values.grad_scaler_growth_tracker = 1;
          bool rejected = false;
          try {
            owner->stage_resume(state, invalid, draws);
          } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()) ==
                       "saved gradient scaler requires the admitted FP16 precision";
          }
          require(rejected, "Resume accepted FP16 scaler state on the FP32 trajectory");
          owner->commit_resume();
          require(owner->schedule() == before && torch::equal(parameter, original),
                  "a rejected Resume candidate installed live values");
        }
        owner->stage_resume(state, *saved, draws);
        require(owner->schedule() == before, "Resume installed a scheduler before agreement");
        owner->commit_resume();
        require(owner->schedule() == saved->values.schedule,
                "Resume did not install its admitted clock");
      }
      owner->start(workers);
      if (backward_gate && grouped && slice.count) {
        auto& lanes = TrainingPreparationTestAccess::lanes(*owner);
        require(lanes.gradient_leaves().size() == 2,
                "grouped preparation requires two physical lanes");
        install_backward_hold(TrainingPreparationTestAccess::model(lanes, 0));
      }
      owner->begin_epoch(draws);
      trace("constructed");
      return owner;
    };
    const auto save = [&](TrainingModel& owner, const std::filesystem::path& path) {
      auto metadata =
          model_checkpoint_metadata(owner.model(), "native-fixture", "seeded-native-fixture.pt");
      auto publication = owner.begin_publication();
      owner.save_resume(path, metadata, "prepared-training", "original.json", request);
      publication.finish();
      auto state = decode_model_state(path);
      return detail::read_training_continuation(*state.admitted_archive())->values;
    };
    std::vector<TrainingScheduleState> clocks;
    std::vector<double> losses;
    const auto rng_state = [&] {
      return std::pair{
        at::detail::getDefaultCPUGenerator().get_state(),
        at::cuda::detail::getDefaultCUDAGenerator(tc::checked_device_index(device)).get_state()};
    };
    std::vector<std::pair<torch::Tensor, torch::Tensor>> random;
    detail::TrainingContinuationValues admitted;
    std::vector<NormalizedModelStateEntry> expected;
    {
      auto immediate = construct();
      while (!immediate->exhausted()) {
        trace("immediate_attempt_begin", clocks.size());
        require(immediate->attempt() == attempt_images,
                "immediate training skipped a finite update");
        trace("immediate_attempt_completed", clocks.size());
        // Exercise normal admission with the very same owner, seed, and schedule.
        // Discarding ephemeral work changes neither RNG nor saved donor history.
        TrainingPreparationTestAccess::lanes(*immediate).discard_prepared();
        clocks.push_back(immediate->schedule());
        random.push_back(rng_state());
        losses.push_back(immediate->progress(TrainingPhase::Train).step_loss);
        if (clocks.size() == 3)
          admitted = save(*immediate, root / "immediate.pt");
      }
      immediate->end_epoch();
      expected = host_training_state(*immediate);
    }
    require(request.recipe.optimizer == TrainOptimizerKind::SGD && request.clip_max_norm > 0 &&
                request.recipe.weight_decay == 0,
            "preparation rounding scale requires clipped SGD without weight decay");
    double momentum_bound = 0, update_path_bound = 0;
    for (const auto& clock : clocks) {
      momentum_bound = clock.held_momentum * momentum_bound + request.clip_max_norm;
      const auto direction_bound =
          request.recipe.nesterov ? request.clip_max_norm + clock.held_momentum * momentum_bound
                                  : momentum_bound;
      update_path_bound += *std::ranges::max_element(clock.absolute_lrs) * direction_bound;
    }
    const double absolute_roundoff = kPreparationRelativeRoundoff * update_path_bound;
    if (tracing) {
      const nlohmann::json record{{"event", "test.training_preparation_roundoff"},
                                  {"preset", preset.empty() ? "default" : preset},
                                  {"rank", distributed.rank},
                                  {"relative", kPreparationRelativeRoundoff},
                                  {"absolute", absolute_roundoff},
                                  {"clipped_sgd_path_bound", update_path_bound},
                                  {"updates", clocks.size()}};
      std::fprintf(stderr, "%s\n", record.dump().c_str());
    }
    if (tracing && config.has_keypoints()) {
      // Separate execution-policy differences from the workload's own repeated
      // CUDA reductions. This diagnostic never supplies acceptance expectations.
      auto repeated = construct();
      while (!repeated->exhausted()) {
        require(repeated->attempt() == attempt_images, "immediate control skipped an update");
        TrainingPreparationTestAccess::lanes(*repeated).discard_prepared();
      }
      repeated->end_epoch();
      const auto state = host_training_state(*repeated);
      for (std::size_t index = 0; index < state.size(); ++index) {
        if (torch::equal(state[index].tensor, expected[index].tensor))
          continue;
        const nlohmann::json record{
          {"event", "test.training_preparation_control"},
          {"preset", preset},
          {"parameter", state[index].name},
          {"maximum_difference",
           (state[index].tensor.to(torch::kFloat64) - expected[index].tensor.to(torch::kFloat64))
               .abs()
               .max()
               .item<double>()}};
        std::fprintf(stderr, "%s\n", record.dump().c_str());
      }
    }
    const auto checkpoint = root / "prepared.pt";
    {
      PreparedBackwardGate* held_backward = nullptr;
      auto prepared = construct({}, &held_backward);
      auto& lanes = TrainingPreparationTestAccess::lanes(*prepared);
      for (std::size_t step = 0; !prepared->exhausted(); ++step) {
        if (step == 2 && slice.count) {
          // Both target slots and all model workspaces have completed ordinary
          // attempts before the deterministic hold; first-use growth is separate.
          lanes.discard_prepared();
          PreparedBackwardGate gate(device);
          held_backward = &gate;
          const auto next_draw = (step + 1) * lanes_per_attempt;
          mmltk::testsupport::TestGate delayed_count("second contribution count");
          if (grouped)
            TrainingPreparationTestAccess::before_count(
                lanes, [receipt = delayed_count.receipt()](std::size_t lane) {
                  if (lane == 1)
                    receipt.ArriveAndWait();
                });
          const mmltk::testsupport::ScopedTestCleanup clear_gate([&] { held_backward = nullptr; });
          signal = std::make_shared<PreparedUploadSignal>();
          auto uploaded = signal->uploaded.get_future();
          TrainingPreparationTestAccess::observe(
              lanes, [&](const PreparedTargets* targets, std::uintptr_t copy_stream,
                         std::exception_ptr failure) {
                if (failure) {
                  signal->fail(std::move(failure));
                  return;
                }
                try {
                  require(targets != nullptr, "successful preparation has no target view");
                  const auto stream =
                      tc::external_torch_cuda_stream(copy_stream, tc::checked_device_index(device));
                  tc::TorchCudaStreamGuard guard(stream);
                  trace("future_upload_sync_begin", step);
                  stream.synchronize();
                  trace("future_upload_sync_completed", step);
                  require(!gate.armed.load() && !gate.complete.query(),
                          "next targets did not finish uploading during held backward");
                  auto identities = targets->all_image_ids.cpu();
                  require(targets->microbatch_key == draws->schedule->microbatch_keys[next_draw],
                          "prepared target draw key differs");
                  if (!signal->delivered.exchange(true))
                    signal->uploaded.set_value(std::move(identities));
                  trace("future_upload_published", step);
                  signal->release_worker.acquire();
                  trace("future_worker_released", step);
                } catch (...) {
                  signal->fail(std::current_exception());
                  throw;
                }
              });
          auto attempt = mmltk::testsupport::launch_async([&] {
            tc::TorchCudaStreamGuard guard(launch);
            ScopedRuntimeContext scope(&runtime);
            return prepared->attempt();
          });
          const auto settle_preparation = [&] {
            TrainingPreparationTestAccess::observe(lanes, {});
            TrainingPreparationTestAccess::before_count(lanes, {});
            workers->wait_idle();
            signal.reset();
          };
          try {
            if (grouped)
              require(delayed_count.WaitEntered(std::chrono::seconds{20}),
                      "second contribution did not hold its count and loader slot");
            const auto identities = mmltk::testsupport::await_test_future(
                uploaded, "prepared target upload during held backward", std::chrono::seconds{20});
            trace("received_future_upload", step);
            for (std::size_t image = 0; image < slice.count; ++image)
              require(identities[image].item<std::int64_t>() ==
                          draws->schedule->image_indices[next_draw * request.batch_size +
                                                         slice.begin + image] +
                              1,
                      "prepared target identities differ from the exact future rank slice");
            TrainingDonorHistory extra(1, request.batch_size);
            bool duplicate_rejected = false;
            try {
              lanes.prepare_next(0, extra, draws->schedule, slice, request.seed, 0,
                                 distributed.rank, next_draw + 1, false);
            } catch (const std::logic_error&) {
              duplicate_rejected = true;
            }
            require(duplicate_rejected, "training admitted a second future preparation");
            trace("backward_release_begin", step);
            delayed_count.Release();
            gate.release();
            trace("backward_released", step);
            require(mmltk::testsupport::await_test_future(
                        attempt, "committed update while the next preparation is held",
                        std::chrono::seconds{20}) == attempt_images,
                    "held training update was lost");
            trace("held_attempt_completed", step);
            // The worker is still holding only the completed future preparation.
            // Publication must freeze the admitted trajectory without waiting for it.
            trace("held_publication_begin", step);
            const auto saved = save(*prepared, checkpoint);
            trace("held_publication_completed", step);
            require(saved.data == admitted.data && saved.schedule == admitted.schedule,
                    "speculative preparation entered saved donor or sampler state");
            signal->release_worker.release();
            settle_preparation();
          } catch (...) {
            trace("held_attempt_unwinding", step);
            delayed_count.Release();
            gate.release();
            signal->release_worker.release();
            if (attempt.valid())
              try {
                (void)attempt.get();
              } catch (...) {
              }
            settle_preparation();
            throw;
          }
        } else {
          trace("prepared_attempt_begin", step);
          require(prepared->attempt() == attempt_images,
                  "prepared training skipped a finite update");
          trace("prepared_attempt_completed", step);
          if (step == 2) {
            const auto saved = save(*prepared, checkpoint);
            require(saved.data == admitted.data && saved.schedule == admitted.schedule,
                    "empty rank preparation changed continuation");
          }
        }
        const auto [cpu, cuda] = rng_state();
        require(
            torch::equal(cpu, random.at(step).first) && torch::equal(cuda, random.at(step).second),
            "lookahead advanced a global random generator");
        require(prepared->schedule() == clocks.at(step), "lookahead changed the optimizer clock");
        const auto actual_loss = prepared->progress(TrainingPhase::Train).step_loss;
        require(
            std::isfinite(actual_loss) && std::abs(actual_loss - losses.at(step)) <=
                                              kPreparationLossFloor + kPreparationRelativeRoundoff *
                                                                          std::abs(losses.at(step)),
            "lookahead used a different parameter version");
      }
      require(!lanes.has_prepared(), "training prepared across an epoch boundary");
      require(prepared->attempt() == 0, "exhausted epoch admitted another draw");
      prepared->end_epoch();
      equal_training_state(host_training_state(*prepared), expected, "lookahead",
                           absolute_roundoff);
    }
    {
      auto resumed = construct(checkpoint);
      require(resumed->schedule() == admitted.schedule, "Resume restored speculative progress");
      while (!resumed->exhausted())
        require(resumed->attempt() == attempt_images, "resumed training skipped a finite update");
      resumed->end_epoch();
      equal_training_state(host_training_state(*resumed), expected, "resume", absolute_roundoff);
    }
    require(failures == 0, "healthy preparation invoked the global failure path");
    if (!distributed.enabled) {
      TrainingDonorHistory history(1, request.batch_size);
      auto cancelled = construct();
      auto& lanes = TrainingPreparationTestAccess::lanes(*cancelled);
      TrainingPreparationTestAccess::observe(
          lanes, [](const PreparedTargets*, std::uintptr_t, std::exception_ptr) {
            throw std::runtime_error("unadmitted preparation error");
          });
      require(cancelled->attempt() == attempt_images,
              "deferred-failure fixture lost its initial update");
      workers->wait_idle();
      require(failures == 0, "unadmitted preparation error reached the preceding attempt");
      TrainingPreparationTestAccess::observe(lanes, {});
      const auto prepare_invalid = [&] {
        lanes.discard_prepared();
        const auto before = cancelled->schedule();
        auto invalid = std::make_shared<data::DatasetIndexSchedule>(*draws->schedule);
        invalid->image_indices[before.consumed_microbatches * request.batch_size] =
            static_cast<std::uint32_t>(catalog_loader->num_images());
        lanes.prepare_next(0, history, invalid, slice, request.seed, 0, 0,
                           before.consumed_microbatches, false);
        workers->wait_idle();
        require(failures == 0 && cancelled->schedule() == before,
                "future preparation failure cancelled an admitted update");
        return before;
      };
      (void)prepare_invalid();
      lanes.discard_prepared();
      require(cancelled->attempt() == attempt_images,
              "discarded future failure leaked into normal admission");
      const auto before = prepare_invalid();
      bool original_failure = false;
      try {
        (void)cancelled->attempt();
      } catch (const std::invalid_argument& error) {
        original_failure =
            std::string_view(error.what()) == "scheduled annotation image is outside dataset";
      }
      require(original_failure && failures > 0 && cancelled->schedule() == before,
              "future failure lost its original cause or advanced admission");
    }
    if (!distributed.enabled && grouped) {
      TrainingDonorHistory history(request.lanes, request.batch_size);
      auto mismatch = construct();
      auto& lanes = TrainingPreparationTestAccess::lanes(*mismatch);
      const auto before = mismatch->schedule();
      lanes.prepare_next(1, history, draws->schedule, slice, request.seed, 0, 0,
                         before.consumed_microbatches, false);
      bool rejected = false;
      try {
        (void)mismatch->attempt();
      } catch (const std::logic_error& error) {
        rejected =
            std::string_view(error.what()) == "prepared training draw differs from admission";
      }
      require(rejected && before == mismatch->schedule(),
              "training admitted the prospective draw on a different lane");
    }
    if (!distributed.enabled && grouped && preset.empty()) {
      // Lane one can be waiting on the only pixel slot when lane zero fails.
      // Observe the actual release stream and the first cause reaching the session.
      struct CheckoutFailure {
        cudaStream_t lane = nullptr, recorded = nullptr;
        unsigned calls = 0;
        std::exception_ptr first;
        std::once_flag reported;
      };

      static thread_local std::weak_ptr<CheckoutFailure> fault;
      record_consumer = +[](cudaEvent_t event, cudaStream_t stream) {
        const auto observed = fault.lock();
        if (!observed)
          return cudaEventRecord(event, stream);
        observed->recorded = stream;
        ++observed->calls;
        return cudaErrorInvalidResourceHandle;
      };
      for (const bool primary : {false, true}) {
        auto observed = std::make_shared<CheckoutFailure>();
        observe_failure = [&](std::exception_ptr error) {
          std::call_once(observed->reported, [&] { observed->first = error; });
        };
        auto model = construct();
        auto& lanes = TrainingPreparationTestAccess::lanes(*model);
        TrainingPreparationTestAccess::before_count(lanes, [&](std::size_t lane) {
          if (lane)
            return;
          observed->lane = tc::getCurrentCUDAStream(tc::checked_device_index(device)).stream();
          fault = observed;
          if (primary)
            throw std::runtime_error("training target count publication failed");
        });
        bool failed = false;
        try {
          (void)model->attempt();
        } catch (...) {
          failed = true;
        }
        require(failed && observed->first,
                "failed pixel checkout did not reach the training session");
        require(observed->calls == 1 && observed->recorded != nullptr,
                "training pixel checkout did not record its consumer exactly once");
        require((observed->lane == observed->recorded) == primary,
                "training checkout used the wrong final augmentation stream");
        try {
          std::rethrow_exception(observed->first);
        } catch (const mmltk::backend::ml::runtime::CudaOperationError& error) {
          require(!primary && error.status() == cudaErrorInvalidResourceHandle,
                  "training release lost its CUDA status");
        } catch (const mmltk::frameworks::gpu::CudaError& error) {
          require(!primary && error.status() == cudaErrorInvalidResourceHandle,
                  "blocked training checkout lost the first physical release failure");
        } catch (const std::runtime_error& error) {
          require(primary &&
                      std::string_view(error.what()) == "training target count publication failed",
                  "secondary release failure replaced the primary worker error");
        }
      }
      observe_failure = {};
      record_consumer = &cudaEventRecord;
    }
    if (!grouped && preset.empty()) {
      // Inject a real nonfinite gradient before the reducer hook. A skipped AMP
      // update still consumes its donors, scheduler position and EMA age. The
      // prepared successor must use the reduced scale and the unchanged weights.
      precision.autocast_dtype = at::kHalf;
      request.precision = ComputePrecision::Float16;
      request.use_ema = true;
      std::optional<detail::TrainingContinuationValues> control;
      std::vector<NormalizedModelStateEntry> control_weights;
      // This case controls one injected overflow. The production initial scale
      // can still overflow naturally after one backoff, so admit a genuine saved
      // initial state with a moderate scale before testing its finite successor.
      constexpr double initial_scale = 128.0;
      const auto amp_seed = root / "controlled-amp-start.pt";
      {
        auto owner = construct();
        const auto original = root / "initial-amp-start.pt";
        static_cast<void>(save(*owner, original));
        owner.reset();
        torch::serialize::InputArchive saved;
        saved.load_from(original.string(), torch::Device(torch::kCPU));
        require(detail::read_training_configuration(saved).precision == ComputePrecision::Float16,
                "saved AMP trajectory lost FP16 precision");
        const auto with_scale = [&](double scale) {
          torch::serialize::OutputArchive initialized;
          copy_checkpoint_archive(saved, initialized, "grad_scaler_scale");
          initialized.write("grad_scaler_scale", c10::IValue(scale));
          initialized.save_to(amp_seed.string());
        };
        if (!distributed.enabled) {
          for (const double invalid :
               {1e-100, static_cast<double>(std::numeric_limits<float>::denorm_min())}) {
            with_scale(invalid);
            auto state = decode_model_state(amp_seed);
            bool rejected = false;
            try {
              static_cast<void>(detail::read_training_continuation(*state.admitted_archive()));
            } catch (const std::runtime_error& error) {
              rejected = std::string_view(error.what()) ==
                         "native RF-DETR resume checkpoint gradient scaler state is invalid";
            }
            require(rejected,
                    "FP16 Resume admitted an unusable scale or inverse scale before staging");
          }
        }
        with_scale(initial_scale);
      }
      for (bool carry_preparation : {false, true}) {
        auto owner = construct(amp_seed);
        const auto initial = host_training_state(*owner);
        inject_overflow.store(distributed.rank == 0);
        require(owner->attempt() == 0 && owner->schedule().consumed_attempts == 1 &&
                    owner->schedule().successful_updates == 0,
                "AMP overflow advanced the optimizer");
        equal_training_state(host_training_state(*owner), initial, "overflow skip", 0);
        inject_overflow.store(false);
        if (!carry_preparation) {
          TrainingPreparationTestAccess::lanes(*owner).discard_prepared();
          const auto path = root / "overflow-before-success.pt";
          const auto skipped = save(*owner, path);
          require(skipped.ema_completed_updates == 1 && skipped.schedule.consumed_attempts == 1 &&
                      skipped.schedule.successful_updates == 0 &&
                      skipped.grad_scaler_scale == initial_scale / 2,
                  "save changed the skipped AMP attempt");
          owner.reset();
          owner = construct(path);
          require(owner->schedule() == skipped.schedule, "Resume changed the overflow clocks");
          equal_training_state(host_training_state(*owner), initial, "overflow resume", 0);
        }
        const auto successful_images = owner->attempt();
        const auto saved = save(
            *owner, root / (carry_preparation ? "prepared-overflow.pt" : "immediate-overflow.pt"));
        require(
            successful_images == attempt_images && owner->schedule().successful_updates == 1,
            "finite FP16 successor missed its update: images=" + std::to_string(successful_images) +
                ", expected=" + std::to_string(attempt_images) +
                ", updates=" + std::to_string(owner->schedule().successful_updates) +
                ", attempts=" + std::to_string(owner->schedule().consumed_attempts) +
                ", scale=" + std::to_string(saved.grad_scaler_scale) +
                ", prepared=" + std::to_string(carry_preparation));
        require(saved.ema_completed_updates == 2 && saved.grad_scaler_scale == initial_scale / 2,
                "overflow lost the EMA or scaler decision");
        if (control) {
          require(saved.data == control->data && saved.schedule == control->schedule &&
                      saved.grad_scaler_scale == control->grad_scaler_scale &&
                      saved.grad_scaler_growth_tracker == control->grad_scaler_growth_tracker,
                  "lookahead changed overflow continuation");
          equal_training_state(host_training_state(*owner), control_weights, "overflow successor",
                               absolute_roundoff);
          auto immediate = decode_model_state(root / "immediate-overflow.pt");
          auto prepared = decode_model_state(root / "prepared-overflow.pt");
          for (const auto* key : {"optimizer", "ema_state"}) {
            torch::serialize::InputArchive a, b;
            immediate.admitted_archive()->read(key, a);
            prepared.admitted_archive()->read(key, b);
            compare_trajectory_archive(a, b);
          }
        } else {
          control = saved;
          control_weights = host_training_state(*owner);
        }
      }
    }
    require(draws->schedule->image_indices == initial_draws.image_indices &&
                draws->schedule->draw_keys == initial_draws.draw_keys &&
                draws->schedule->microbatch_keys == initial_draws.microbatch_keys,
            "preparation mutated the immutable sampler");
  }
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
