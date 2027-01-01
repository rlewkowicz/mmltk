#pragma once
#include <cstdint>
#include <sstream>
#include <ATen/Context.h>
#include "test_support/async/async_test_utils.hpp"
#include <functional>
#include <string>
#include <stdexcept>
#include "backend/models/rfdetr/training/checkpoint/detail/training_continuation.h"
#include <string_view>
#include <torch/types.h>
#include <torch/serialize.h>
#include <optional>
#include <utility>
#include "backend/ml/cuda/tensor_readback.h"

namespace mmltk::backend::models::rfdetr::testsupport {
// Seeding alone does not select deterministic cuDNN backward algorithms.
class DeterministicConvolution final {
  struct Restore {
    bool deterministic = at::globalContext().deterministicCuDNN();
    bool benchmark = at::globalContext().benchmarkCuDNN();

    void operator()() const {
      at::globalContext().setDeterministicCuDNN(deterministic);
      at::globalContext().setBenchmarkCuDNN(benchmark);
    }
  };

  mmltk::testsupport::ScopedTestCleanup<Restore> restore_{Restore{}};

public:
  DeterministicConvolution() {
    at::globalContext().setDeterministicCuDNN(true);
    at::globalContext().setBenchmarkCuDNN(false);
  }
};

inline detail::TrainingContinuationValues continuation_values(
    const TrainRequest& request, detail::TrainingContinuationValues values) {
  values.execution = derive_execution_facts(request, 0);
  const auto k = values.execution.microbatches_per_attempt;
  TrainingSchedule schedule(request.recipe, {request.recipe.lr}, {TrainingGroupRole::Ordinary},
                            request.epochs, k, k);
  schedule.begin_epoch(values.epoch);
  for (std::uint64_t i = 0; i < k; ++i)
    schedule.consume_microbatch();
  schedule.prepare_attempt();
  schedule.finish_attempt(true);
  values.schedule = schedule.state();
  values.data.plan_hash = 1;
  values.data.epoch = values.epoch + 1;
  values.data.model_id = request.lane_configuration.mode == TrainLaneMode::SharedGradients
                             ? 0
                             : request.lane_configuration.models.front().model_id;
  values.data.donors.resize(checked_training_product(
      request.batch_size,
      request.lane_configuration.mode == TrainLaneMode::SharedGradients ? request.lanes : 1));
  return values;
}

// Keep the complete event, parameter and tensor inventory. Only the
// numeric tolerance differs between exact restoration and repartition.
inline void compare_checkpoint_archive(
    torch::serialize::InputArchive& left, torch::serialize::InputArchive& right,
    std::function_ref<void(const std::string&, const torch::Tensor&, const torch::Tensor&)> compare,
    const std::string& path = {}) {
  if (left.keys() != right.keys())
    throw std::runtime_error("archive inventory differs at " + path);
  for (const auto& key : left.keys()) {
    const auto name = path + "/" + key;
    torch::serialize::InputArchive a, b;
    if (left.try_read(key, a)) {
      if (!right.try_read(key, b))
        throw std::runtime_error("missing nested archive at " + name);
      compare_checkpoint_archive(a, b, compare, name);
      continue;
    }
    c10::IValue first, second;
    left.read(key, first);
    right.read(key, second);
    if (first.isTensor() && second.isTensor())
      compare(name, first.toTensor(), second.toTensor());
    else if (first.isTensor() || second.isTensor() || !(first == second))
      throw std::runtime_error("archive scalar differs at " + name);
  }
}

// Preserve nested optimizer/state archives while changing one top-level fact.
inline void copy_checkpoint_archive(torch::serialize::InputArchive& source,
                                    torch::serialize::OutputArchive& destination,
                                    std::string_view omitted = {}) {
  for (const auto& key : source.keys()) {
    if (key == omitted)
      continue;
    torch::serialize::InputArchive child;
    if (source.try_read(key, child)) {
      torch::serialize::OutputArchive output;
      copy_checkpoint_archive(child, output);
      destination.write(key, output);
    } else {
      c10::IValue value;
      source.read(key, value);
      destination.write(key, value);
    }
  }
}

inline torch::serialize::InputArchive checkpoint_input(
    torch::serialize::OutputArchive& output,
    std::optional<torch::Device> device = torch::Device(torch::kCPU)) {
  std::stringstream bytes;
  output.save_to(bytes);
  torch::serialize::InputArchive input;
  input.load_from(bytes, device);
  return input;
}

// Poison interleaved storage so readers must respect the byte tensor's stride.
[[nodiscard]] inline torch::Tensor strided_checkpoint_bytes(const torch::Tensor& bytes) {
  auto storage = torch::full({bytes.numel(), 2}, 255, bytes.options());
  auto view = storage.select(1, 0);
  view.copy_(bytes);
  return view;
}

// The archive borrows staged CPU tensors. Consume it while readback still owns
// their storage; only serialized bytes or a freshly loaded archive may escape.
template <class Optimizer, class Consumer>
auto with_optimizer_checkpoint(Optimizer& optimizer, Consumer&& consume) {
  mmltk::backend::ml::cuda::TensorReadbackBuffers readback;
  readback.Begin();
  optimizer.reserve_checkpoint(readback, 0);
  torch::serialize::OutputArchive output;
  optimizer.save(output, readback, 0);
  readback.Complete();
  return std::forward<Consumer>(consume)(output);
}

template <class Optimizer>
torch::serialize::InputArchive optimizer_checkpoint(Optimizer& optimizer,
                                                    std::optional<torch::Device> device = {}) {
  return with_optimizer_checkpoint(optimizer,
                                   [&](auto& output) { return checkpoint_input(output, device); });
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
