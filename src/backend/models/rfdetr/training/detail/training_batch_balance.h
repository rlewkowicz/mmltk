#pragma once
#include <array>
#include <ATen/cuda/CUDAEvent.h>
#include <cuda_runtime_api.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <inplace_vector>
#include <memory>
#include <vector>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::backend::models::rfdetr {
struct DistributedContext;
struct TrainingEpochDraws;
namespace detail {
// Isolate auxiliary model construction and forward work from training RNG.
void with_preserved_training_generators(int device, std::function_ref<void()> work);
inline constexpr std::size_t kMeasuredBatchWindows = 3;
using TrainingBatchWindows = std::array<double, kMeasuredBatchWindows>;
struct TrainingBatchMeasurement final {
 std::inplace_vector<TrainingBatchWindows, kMaximumTrainingDevices> elapsed;
 std::inplace_vector<TrainingBatchWindows, kMaximumTrainingDevices> input_and_compute;
 TrainingBatchGrant grant;
 bool feasible = true, deadline{};
};
struct TrainingBatchAdmission final {
 std::vector<int> counts;
 TrainingBatchGrant grant;
 TrainingBatchWindows slowest{};
 std::size_t candidates{};
};
[[nodiscard]] TrainingBatchAdmission search_training_batches(
 const TrainRequest&, const TrainingBatchPartition& initial, std::function_ref<TrainingBatchMeasurement(const TrainRequest&, const TrainingBatchPartition&)> measure);
[[nodiscard]] std::shared_ptr<const TrainingEpochDraws> batch_trial_draws(const TrainingEpochDraws&, std::size_t batch);
class TrainingBatchTrial final {
public:
 TrainingBatchTrial(const TrainRequest&, const DistributedContext&);
 void measure(std::function_ref<void()> attempt, std::function_ref<void()> after_warmup);
 void local_ready();
 void finish(int workers);
 [[nodiscard]] TrainingBatchMeasurement result(std::chrono::steady_clock::time_point deadline) const;

private:
 void sample_memory();
 const TrainRequest& request_;
 const DistributedContext& group_;
 TrainingBatchWindows elapsed_{}, input_and_compute_{};
 at::cuda::CUDAEvent start_{cudaEventDefault}, ready_{cudaEventDefault};
 bool marked_{};
 std::uint64_t baseline_{}, physical_peak_{}, physical_total_{}, transient_peak_{};
 int workers_{};
};
[[nodiscard]] TrainingBatchAdmission calibrate_training_batches(
 const TrainRequest&, const TrainingBatchPartition& initial, const DistributedContext&, std::function_ref<void(const TrainRequest&, const TrainingBatchPartition&, TrainingBatchTrial&)> run);
[[nodiscard]] bool training_memory_fits(std::uint64_t used, std::uint64_t total, std::uint64_t reserve, std::uint64_t demand, std::uint64_t resident = 0) noexcept;
[[nodiscard]] std::uint64_t training_allocator_residency(int device);
void require_training_memory_grant(const TrainRequest&, const DistributedContext&, const TrainingBatchGrant&, std::uint64_t baseline_reserved);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
