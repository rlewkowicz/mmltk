#include "backend/ml/torch/tests/catch_support.h"
#include "training_gradient_fixture.h"
#include "optimization/training_ops_private.h"
#include "distributed/detail/training_gradient_reducer.h"
#include "detail/training_step.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "pch_std.h"
#include <catch2/matchers/catch_matchers.hpp>
namespace rf = mmltk::backend::models::rfdetr;

TEST_CASE("Gradient attempts preserve logical objectives across physical capacity",
          "[rfdetr][training][gradient]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; reducer coverage unverified");
  const rf::DistributedContext group;
  REQUIRE_NOTHROW(rf::testsupport::exercise_training_initialization(group, 0));
  REQUIRE_NOTHROW(rf::testsupport::exercise_gradient_trajectory(group, 0));
  REQUIRE_NOTHROW(rf::testsupport::exercise_bounded_gradient_buckets(0));
}

TEST_CASE("Early gradient bucket launches before a held late backward returns",
          "[rfdetr][training][gradient][overlap]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; overlap coverage unverified");
  const rf::DistributedContext group;
  REQUIRE_NOTHROW(rf::testsupport::exercise_early_bucket_overlap(group, 0));
}

TEST_CASE("Single-contribution gradients retain exclusive storage and isolate aliases",
          "[rfdetr][training][gradient]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; direct gradient coverage unverified");
  REQUIRE_NOTHROW(rf::testsupport::exercise_direct_gradients(0));
}

TEST_CASE("Gradient cancellation seals admission and wakes count consumers",
          "[rfdetr][training][gradient][cancel]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; cancellation coverage unverified");
  namespace tc = mmltk::backend::ml::cuda;
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(0));
  const rf::DistributedContext group;
  auto parameter =
      torch::ones({2}, torch::TensorOptions().device(tc::cuda_device(0)).requires_grad(true));
  rf::TrainingGradientReducer reducer(group, 0, tc::getCurrentCUDAStream(0), {"parameter"},
                                      {parameter}, {{parameter}});
  rf::TrainingTargetCounts counts(1, 2, 0, group);
  counts.begin_attempt();
  counts.begin_wave(1);
  reducer.begin_attempt(2);
  reducer.arm(0);
  static_cast<void>(
      rf::TrainingStep(2, 1, false, at::kFloat).gradients(parameter.square().sum(), {parameter}));
  reducer.collect(0);
  auto waiting = std::async(std::launch::async, [&] {
    tc::TorchCudaDeviceGuard device(tc::checked_device_index(0));
    try {
      static_cast<void>(counts.consume(0, tc::getCurrentCUDAStream(0).stream()));
    } catch (const std::runtime_error& error) {
      return std::string(error.what());
    }
    return std::string{};
  });
  const auto failure = std::make_exception_ptr(std::runtime_error("first training failure"));
  counts.fail(failure);
  reducer.abort(failure);
  CHECK(waiting.get() == "first training failure");
  CHECK_THROWS_WITH(reducer.contribute_empty(), "first training failure");
  CHECK_THROWS_WITH(reducer.begin_attempt(1), "first training failure");
  CHECK_FALSE(parameter.grad().defined());
}

TEST_CASE("Failure after an early bucket retains custody until retirement",
          "[rfdetr][training][gradient][cancel]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; early failure custody unverified");
  const rf::DistributedContext group;
  REQUIRE_THROWS_WITH(rf::testsupport::exercise_early_bucket_overlap(group, 0, true),
                      "injected failure after early gradient bucket");
}

TEST_CASE("Collective slots retain uncertain physical work and reclaim settled buffers",
          "[rfdetr][training][gradient][custody]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; collective custody unverified");
  REQUIRE_NOTHROW(rf::testsupport::exercise_collective_custody(0));
}

TEST_CASE("Target count attempts join the metric handoff across streams",
          "[rfdetr][training][gradient][custody]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; count handoff coverage unverified");
  REQUIRE_NOTHROW(rf::testsupport::exercise_target_count_handoff({}, 0));
}

TEST_CASE("Target count admission seals each wave and exact logical attempt",
          "[rfdetr][training][gradient]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; count admission coverage unverified");
  namespace tc = mmltk::backend::ml::cuda;
  tc::TorchCudaDeviceGuard guard(tc::checked_device_index(0));
  const rf::DistributedContext group;
  CHECK_THROWS_AS((rf::TrainingTargetCounts{0, 1, 0, group}), std::invalid_argument);
  CHECK_THROWS_AS((rf::TrainingTargetCounts{1, 0, 0, group}), std::invalid_argument);
  rf::TrainingTargetCounts counts(2, 3, 0, group);
  CHECK_THROWS(counts.begin_wave(1));
  CHECK_THROWS(counts.resolve());
  CHECK_THROWS(counts.end_wave());
  CHECK_THROWS(counts.finish_attempt());
  CHECK_THROWS(counts.finalize_attempt());
  for (int attempt = 0; attempt < 2; ++attempt) {
    counts.begin_attempt();
    CHECK_THROWS(counts.begin_attempt());
    CHECK_THROWS(counts.begin_wave(0));
    CHECK_THROWS(counts.begin_wave(3));
    counts.begin_wave(2);
    CHECK_THROWS(counts.begin_wave(1));
    CHECK_THROWS(counts.end_wave());
    CHECK_THROWS(counts.publish(0, -1));
    CHECK_THROWS(counts.publish(2, 1));
    counts.publish(0, 7);
    CHECK_THROWS(counts.publish(0, 7));
    counts.publish(1, 0);
    CHECK_THROWS(counts.publish(1, 0));
    counts.resolve();
    CHECK_THROWS(counts.publish(1, 0));
    counts.resolve();  // Repeated resolution never resubmits scalar collectives.
    auto value = counts.consume(0, tc::getCurrentCUDAStream(0).stream());
    CHECK_THROWS(counts.consume(0, tc::getCurrentCUDAStream(0).stream()));
    CHECK_THROWS(counts.finish_attempt());
    counts.end_wave();
    CHECK_THROWS(counts.consume(0, tc::getCurrentCUDAStream(0).stream()));
    CHECK_THROWS(counts.end_wave());
    CHECK_THROWS(counts.finish_attempt());
    CHECK_THROWS(counts.begin_wave(2));
    counts.begin_wave(1);
    counts.publish(0, 13);
    counts.resolve();
    counts.end_wave();
    CHECK_THROWS(counts.begin_wave(1));
    CHECK_THROWS(counts.finalize_attempt());
    counts.finish_attempt();
    CHECK_THROWS(counts.finish_attempt());
    CHECK_THROWS(counts.begin_attempt());
    tc::getCurrentCUDAStream(0).synchronize();
    counts.finalize_attempt();
    CHECK(value.target_count.item<float>() == 7.F);
    CHECK_THROWS(counts.finalize_attempt());
  }
}
