#include "model.h"

// Exercise destruction at the public model boundary before including any
// definition of the borrowed module.
namespace {
namespace rf = mmltk::backend::models::rfdetr;

bool has_batch_norm(rf::NativeRfDetrModel& model) {
  const auto inventory = model.batch_norm_inventory();
  static_assert(sizeof(rf::detail::BatchNormLayer) > 0);
  return !inventory.empty();
}
}  // namespace

#include "backend/ml/torch/tests/catch_support.h"
#include "layers/batch_moments.h"
#include "layers/detail/synchronized_batch_norm.h"
#include <ATen/ops/var_mean.h>
#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
#include <utility>
#include <optional>

namespace {
namespace core = mmltk::backend::models::rfdetr::detail;

struct Local final : core::BatchNormExchange {
  core::BatchMoments forward_statistics(core::SynchronizedBatchNormImpl& layer,
                                        const torch::Tensor& features) override {
    auto packet = torch::zeros({1, core::BatchMoments::row_width(layer.options.num_features())},
                               torch::kDouble);
    core::write_batch_moments(packet[0], features, 1);
    return core::merge_batch_moments(packet, 1);
  }

  torch::Tensor backward_statistics(core::SynchronizedBatchNormImpl&, const torch::Tensor& sum,
                                    const torch::Tensor& projection) override {
    return torch::stack({sum, projection}).to(torch::kDouble);
  }
};

TEST_CASE("Native LayerNorm training has an empty BatchNorm inventory in eager and trace modes",
          "[rfdetr][training][dma_bn]") {
  rf::NativeRfDetrModel model;
  for (auto mode : {rf::CompilationMode::kNone, rf::CompilationMode::kSelective,
                    rf::CompilationMode::kFullTrace}) {
    model.optimize_for_inference(1, true, mode);
    CHECK_FALSE(has_batch_norm(model));
  }
}

TEST_CASE("BatchNorm packets preserve exact rows across reuse and reject invalid extents",
          "[rfdetr][training][dma_bn]") {
  using core::BatchMoments;
  CHECK(BatchMoments::row_width(2) == 5);
  CHECK_THROWS(BatchMoments::row_width(0));
  CHECK_THROWS(BatchMoments::row_width(std::numeric_limits<std::int64_t>::max()));
  auto rows = torch::tensor({7., 1., -3., 4., 6.}, torch::kDouble).view({1, 5});
  BatchMoments::require_rows(rows, 1);
  CHECK_THROWS(BatchMoments::require_rows(rows, 2));
  CHECK_THROWS(BatchMoments::require_rows(rows.to(torch::kFloat), 1));
  CHECK_THROWS(BatchMoments::require_rows(rows.narrow(1, 0, 4), 1));
  const auto snapshot = core::merge_batch_moments(rows, 1);
  auto expected = rows.clone();
  rows.zero_();
  snapshot.store(rows[0]);
  CHECK(torch::equal(rows, expected));
  CHECK_THROWS(snapshot.store(rows[0].narrow(0, 0, 3)));
}

TEST_CASE("BatchNorm merges ordered unequal feature counts including empty cards",
          "[rfdetr][training][normalization][dma_bn]") {
  auto rows = torch::zeros({4, 5}, torch::kDouble);
  auto input = torch::arange(144, torch::kDouble).reshape({12, 2, 2, 3}) * .125 + 1.e6;
  std::array<int64_t, 3> axes{0, 2, 3};
  for (const auto& counts :
       {std::array{10, 0, 1, 1}, std::array{0, 0, 12, 0}, std::array{3, 3, 3, 3}}) {
    int offset = 0;
    for (int i = 0; i < 4; ++i) {
      core::write_batch_moments(rows[i], input.narrow(0, offset, counts[i]), 4);
      offset += counts[i];
    }
    auto merged = core::merge_batch_moments(rows, 2);
    const auto [variance, mean] = at::var_mean(input, axes, false, false);
    CHECK(merged.count.item<double>() == 72);
    CHECK(torch::allclose(merged.mean, mean, 1e-10, 1e-12));
    CHECK(torch::allclose(merged.m2 / 72, variance, 1e-10, 1e-12));
  }
  // Two contributors with identical image counts and unequal spatial
  // extents have different element weights for each channel.
  rows.zero_();
  auto first = torch::arange(12, torch::kDouble).view({1, 2, 2, 3});
  auto second = torch::arange(16, torch::kDouble).view({1, 2, 4, 2}) - 13.;
  core::write_batch_moments(rows[0], first, 4);
  core::write_batch_moments(rows[2], second, 4);
  const auto together =
      torch::cat({first.view({2, -1}), second.view({2, -1})}, 1).view({1, 2, 1, -1});
  const auto [variance, mean] = at::var_mean(together, axes, false, false);
  const auto mixed = core::merge_batch_moments(rows, 2);
  CHECK(mixed.count.item<double>() == 14);
  CHECK(torch::allclose(mixed.mean, mean, 1e-10, 1e-12));
  CHECK(torch::allclose(mixed.m2 / 14, variance, 1e-10, 1e-12));
  rows.zero_();
  auto empty = core::merge_batch_moments(rows, 2);
  CHECK(empty.count.item<double>() == 0);
  CHECK(empty.m2.eq(0).all().item<bool>());
  rows[0][0].fill_((int64_t{1} << 34) + 1);
  rows[2][0].fill_((int64_t{1} << 35) + 3);
  CHECK(core::merge_batch_moments(rows, 2).count.item<int64_t>() == (int64_t{3} << 34) + 4);
}

void check_batch_norm_state(const core::SynchronizedBatchNorm& actual,
                            const torch::nn::BatchNorm2d& expected) {
  CHECK(torch::allclose(actual->weight.grad(), expected->weight.grad(), 2e-5, 2e-6));
  CHECK(torch::allclose(actual->bias.grad(), expected->bias.grad(), 2e-5, 2e-6));
  CHECK(torch::allclose(actual->running_mean, expected->running_mean, 2e-5, 2e-6));
  CHECK(torch::allclose(actual->running_var, expected->running_var, 2e-5, 2e-6));
}

TEST_CASE("Mixed precision BatchNorm retains float master statistics and affine gradients",
          "[dma_bn][rfdetr][training]") {
  Local local;
  for (const auto& [dtype, bound] :
       {std::pair{at::kHalf, 2.e-3}, std::pair{at::kBFloat16, 2.e-2}}) {
    core::SynchronizedBatchNorm actual(3);
    torch::nn::BatchNorm2d expected(3);
    actual->bind(&local);
    auto input =
        torch::arange(96, torch::kFloat).sin().view({4, 3, 2, 4}).to(dtype).set_requires_grad(true);
    auto reference = input.detach().to(torch::kFloat).set_requires_grad(true);
    auto dy = torch::arange(96, torch::kFloat).cos().view_as(input).to(dtype);
    auto y = actual->forward(input);
    auto oracle = expected->forward(reference);
    y.backward(dy);
    oracle.backward(dy.to(torch::kFloat));
    CHECK(y.scalar_type() == dtype);
    CHECK(torch::allclose(y.to(torch::kFloat), oracle, bound, bound));
    CHECK(torch::allclose(input.grad().to(torch::kFloat), reference.grad(), bound, bound));
    check_batch_norm_state(actual, expected);
  }
}

TEST_CASE(
    "Native synchronized BatchNorm preserves donor state keys, gradients and running correction",
    "[rfdetr][training][normalization][dma_bn]") {
  Local local;
  for (bool cumulative : {false, true}) {
    torch::nn::BatchNorm2dOptions options(3);
    if (cumulative)
      options.momentum(std::nullopt);
    options.eps(.003);
    core::SynchronizedBatchNorm actual(options);
    torch::nn::BatchNorm2d oracle(options);
    actual->bind(&local);
    CHECK(actual->named_buffers().keys() == oracle->named_buffers().keys());
    CHECK(actual->named_parameters().keys() == oracle->named_parameters().keys());
    for (int i = 0; i < 3; ++i) {
      auto x = (torch::arange(72, torch::kFloat).reshape({3, 3, 2, 4}).sin() + i * .25)
                   .set_requires_grad(true);
      auto y = x.detach().clone().set_requires_grad(true);
      const auto output = actual->forward(x);
      const auto expected = oracle->forward(y);
      auto gradient = torch::arange(72, torch::kFloat).cos().reshape_as(x);
      output.backward(gradient);
      expected.backward(gradient);
      CHECK(torch::allclose(output, expected, 2e-5, 2e-6));
      CHECK(torch::allclose(x.grad(), y.grad(), 2e-5, 2e-6));
      check_batch_norm_state(actual, oracle);
      CHECK(torch::equal(actual->num_batches_tracked, oracle->num_batches_tracked));
    }
    const auto before = actual->running_var.clone();
    CHECK(actual->forward(torch::empty({0, 3, 1, 1})).numel() == 0);
    CHECK(torch::equal(actual->running_var, before));
    CHECK(actual->num_batches_tracked.item<int64_t>() == 4);
    CHECK_THROWS(actual->forward(torch::ones({1, 3, 1, 1})));
    CHECK(actual->num_batches_tracked.item<int64_t>() == 5);
    CHECK(torch::equal(actual->running_var, before));
    actual->eval();
    CHECK(torch::isfinite(actual->forward(torch::ones({1, 3, 1, 1}))).all().item<bool>());
  }
}

TEST_CASE("Running inventory rejects mixed unowned buffers and respects recursive freezing",
          "[rfdetr][training][dma_bn]") {
  struct Stage final : torch::nn::Module {
    core::SynchronizedBatchNorm fixed{register_module("fixed", core::SynchronizedBatchNorm(3))};
    core::SynchronizedBatchNorm active{register_module("active", core::SynchronizedBatchNorm(3))};

    void add_unknown() { register_buffer("running_mean", torch::zeros({3})); }
  } stage;

  Local exchange;
  for (auto& parameter : stage.fixed->parameters())
    parameter.set_requires_grad(false);
  const auto inventory = core::batch_norm_inventory(stage);
  REQUIRE(inventory.size() == 2);
  CHECK(core::batch_norm_buffer(inventory, "fixed.running_mean") == core::BatchNormBuffer::Mean);
  CHECK(core::batch_norm_buffer(inventory, "active.running_var") ==
        core::BatchNormBuffer::Variance);
  CHECK(core::batch_norm_buffer(inventory, "active.num_batches_tracked") ==
        core::BatchNormBuffer::Batches);
  for (const auto* key : {"active.child.running_mean", "inactive.running_var",
                          "active.num_batches_tracked_copy", "running_mean"}) {
    CHECK(core::batch_norm_buffer(inventory, key) == core::BatchNormBuffer::None);
    CHECK(core::contains_batch_norm_field(key));
  }
  REQUIRE_FALSE(inventory.front().module->active());
  for (auto& layer : inventory)
    layer.module->bind(&exchange);
  auto x = torch::arange(12, torch::kFloat).view({1, 3, 2, 2});
  for (int count = 1; count <= 2; ++count) {
    stage.eval();
    stage.train();
    (void)stage.active->forward(stage.fixed->forward(x));
    CHECK(stage.fixed->num_batches_tracked.item<int64_t>() == 0);
    CHECK(stage.active->num_batches_tracked.item<int64_t>() == count);
  }
  for (auto& parameter : stage.fixed->parameters())
    parameter.set_requires_grad(true);
  stage.train();
  REQUIRE(inventory.front().module->active());
  (void)stage.fixed->forward(x);
  CHECK(stage.fixed->num_batches_tracked.item<int64_t>() == 1);
  stage.add_unknown();
  CHECK_THROWS(core::batch_norm_inventory(stage));
}
}  // namespace
