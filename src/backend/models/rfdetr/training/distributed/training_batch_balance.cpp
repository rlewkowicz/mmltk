#include "detail/training_batch_balance.h"
#include "common/math/checked_arithmetic.h"
#include "input/detail/training_data_plan.h"
#include "detail/training_distributed.h"
#include "backend/data/loading/dataset_index_schedule.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/models/rfdetr/core/reflected_tensor_packet.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <ATen/CPUGeneratorImpl.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include <c10/cuda/CUDACachingAllocator.h>
#include <cuda_runtime_api.h>
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr::detail {
namespace {
/// Uses Torch CUDA stream and device selection for measured model work.
namespace tc = mmltk::backend::ml::cuda;
/// Uses application DMA ownership and CUDA status checks when accounting for physical capacity.
namespace gpu = mmltk::frameworks::gpu;
/// Monotonic clock for scoring and bounding calibration search.
using Clock = std::chrono::steady_clock;
/// Maximum distinct rank-count vectors measured by a search.
constexpr std::size_t maximum_vectors = 16;
/// Elapsed search budget checked after trial observations.
constexpr auto maximum_duration = std::chrono::seconds(60);

/// Adds rank-local memory and worker facts after the two timing series in a double-precision
/// reduction row.
struct BatchContribution final {
  /// Largest sampled occupied card byte count.
  double peak;
  /// Total physical capacity of the sampled card in bytes.
  double total;
  /// Additional transient allocator bytes above the ending reservation.
  double transient;
  /// Numeric flag indicating whether this rank reached the trial deadline.
  double deadline;
  /// Occupied card bytes before the candidate was constructed.
  double baseline;
  /// Required desktop and any unallocated DMA headroom in bytes.
  double reserve;
  /// Resolved worker count represented exactly in the reduction row.
  double workers;
};

/// Projects contribution fields into their shared rank-row offsets.
using ContributionPacket = ReflectedTensorPacket<BatchContribution>;
/// Largest consecutive integer count representable exactly as a double.
constexpr auto largest_exact_count = std::uint64_t{1} << std::numeric_limits<double>::digits;

/// Converts a count for communication and rejects values beyond the exact integer range.
double exact_count(std::uint64_t value) {
  if (value > largest_exact_count)
    throw std::overflow_error("training measurement exceeds exact communication range");
  return static_cast<double>(value);
}

/// Recovers a nonnegative integral measurement within the exact double range.
std::uint64_t measured_count(double value) {
  if (!(value >= 0 && value <= largest_exact_count) || value != std::trunc(value))
    throw std::runtime_error("invalid training measurement count");
  return static_cast<std::uint64_t>(value);
}

/// Apportions images by measured capacity and largest remainders, consuming capacity at rank caps
/// and rejecting exhausted totals.
std::vector<int> proportional(const TrainRequest& request, std::span<double> capacity) {
  const auto width = capacity.size();
  std::vector<int> limits = request.rank_caps;
  if (limits.empty())
    limits.assign(width, static_cast<int>(request.batch_size));
  std::vector<int> result(width);
  int left = static_cast<int>(request.batch_size);
  while (left) {
    const auto total = std::accumulate(capacity.begin(), capacity.end(), 0.);
    if (!(total > 0) || !std::isfinite(total))
      throw std::runtime_error("missing concurrent training capacity");
    std::vector<std::pair<double, std::size_t>> fractions;
    const int remaining = left;
    for (std::size_t i = 0; i < width; ++i) {
      if (capacity[i] == 0)
        continue;
      const double share = remaining * (capacity[i] / total);
      const int add = std::min(limits[i] - result[i], static_cast<int>(share));
      result[i] += add;
      left -= add;
      if (result[i] == limits[i])
        capacity[i] = 0;
      else
        fractions.emplace_back(-(share - std::floor(share)), i);
    }
    std::ranges::sort(fractions);
    for (const auto& fraction : fractions) {
      if (!left)
        break;
      const auto i = fraction.second;
      if (++result[i] == limits[i])
        capacity[i] = 0;
      --left;
    }
  }
  return result;
}

/// Returns peak bytes above a positive baseline and rejects absent or nonpositive demand.
std::uint64_t incremental_demand(std::uint64_t peak, std::uint64_t baseline) {
  if (!baseline || peak <= baseline)
    throw std::runtime_error("missing incremental training memory demand");
  return peak - baseline;
}

/// Queries occupied and total device bytes, rejecting invalid CUDA capacity reports.
std::pair<std::uint64_t, std::uint64_t> device_memory() {
  std::size_t free{}, total{};
  gpu::ensure_cuda_ok(cudaMemGetInfo(&free, &total), "measure joint training memory");
  if (!total || free > total)
    throw std::runtime_error("missing training device capacity");
  return {total - free, total};
}

/// Adds desktop headroom and reserves DMA bytes only when no live source arena is already accounted
/// for.
std::uint64_t additional_reserve(const TrainRequest& request) {
  // The session owns one arena per physical device. cudaMemGetInfo already
  // includes live arenas and external allocations. Keep the full reservation
  // in the grant even on a control route without a resident DMA arena.
  const auto* pool = gpu::DeviceDmaSession::Application().Find(request.device_id);
  const auto extra = pool && pool->available() ? 0U : gpu::kDmaSourceBytes;
  return (static_cast<std::uint64_t>(request.desktop_reserve_mib) << 20) + extra;
}
}  // namespace

TrainingBatchAdmission search_training_batches(
    const TrainRequest& request, const TrainingBatchPartition& initial,
    std::function_ref<TrainingBatchMeasurement(const TrainRequest&, const TrainingBatchPartition&)>
        measure) {
  auto candidate = request;
  std::vector<std::vector<int>> visited;
  visited.reserve(maximum_vectors);
  TrainingBatchAdmission best;
  std::vector<int> proportional_counts;
  bool stop = false;
  const auto visit = [&](const TrainingBatchPartition& partition) {
    candidate.rank_batches.assign_range(partition.counts());
    const auto& counts = candidate.rank_batches;
    const auto cards = partition.card_totals().size();
    if (std::ranges::find(visited, counts) != visited.end())
      return;
    visited.push_back(counts);
    auto sample = measure(candidate, partition);
    if (sample.elapsed.size() != counts.size() ||
        sample.input_and_compute.size() != counts.size() ||
        sample.grant.card_peak_bytes.size() != cards ||
        sample.grant.card_baseline_bytes.size() != cards ||
        sample.grant.rank_workers.size() != counts.size() ||
        std::ranges::any_of(sample.grant.rank_workers, [](int n) { return n <= 0; }) ||
        std::ranges::find(sample.grant.card_peak_bytes, 0U) != sample.grant.card_peak_bytes.end())
      throw std::runtime_error("incomplete concurrent training measurement");
    std::array<double, kMaximumTrainingDevices> capacity{};
    for (std::size_t i = 0; i < counts.size(); ++i) {
      const auto& times = sample.input_and_compute[i];
      for (const auto seconds : times)
        if (!(seconds > 0) || !std::isfinite(seconds))
          throw std::runtime_error("missing measured worker capacity");
      capacity[i] = counts[i] * static_cast<double>(times.size()) /
                    std::accumulate(times.begin(), times.end(), 0.);
    }
    TrainingBatchWindows slowest{};
    for (const auto& worker : sample.elapsed)
      for (std::size_t i = 0; i < slowest.size(); ++i) {
        if (!(worker[i] > 0) || !std::isfinite(worker[i]))
          throw std::runtime_error("invalid training completion time");
        slowest[i] = std::max(slowest[i], worker[i]);
      }
    bool improves = true;
    for (std::size_t i = 0; i < slowest.size(); ++i)
      improves &= slowest[i] < best.slowest[i] * .95;
    if (sample.feasible && (best.counts.empty() || improves)) {
      best.counts = counts;
      best.slowest = slowest;
      best.grant = std::move(sample.grant);
    }
    stop = sample.deadline || visited.size() >= maximum_vectors || !request.automatic_batches;
    if (!stop && visited.size() <= 2)
      proportional_counts = proportional(request, std::span(capacity).first(counts.size()));
  };
  visit(initial);
  if (!stop && !request.rank_batches.empty()) {
    candidate.rank_batches.clear();
    visit(TrainingBatchPartition(candidate));
  }
  const auto propose = [&](const std::vector<int>& counts) {
    candidate.rank_batches = counts;
    visit(TrainingBatchPartition(candidate));
  };
  if (!stop)
    propose(proportional_counts);
  while (!stop) {
    const auto center = best.counts.empty() ? visited.front() : best.counts;
    for (std::size_t from = 0; from < center.size() && !stop; ++from)
      for (std::size_t to = 0; to < center.size() && !stop; ++to) {
        if (from == to || !center[from] ||
            (!request.rank_caps.empty() && center[to] >= request.rank_caps[to]))
          continue;
        auto next = center;
        --next[from];
        ++next[to];
        propose(next);
      }
    if (best.counts.empty() || center == best.counts)
      break;
  }
  if (best.counts.empty())
    throw std::runtime_error("no training placement preserves card and desktop reserves");
  best.candidates = visited.size();
  return best;
}

std::shared_ptr<const TrainingEpochDraws> batch_trial_draws(const TrainingEpochDraws& original,
                                                            std::size_t batch) {
  if (!original.attempts || !original.microbatches || !original.schedule ||
      original.microbatches % original.attempts)
    throw std::invalid_argument("training calibration requires complete admitted draws");
  auto trial = std::make_shared<TrainingEpochDraws>(original);
  auto subset = std::make_shared<data::DatasetIndexSchedule>();
  trial->attempts = 1 + kMeasuredBatchWindows;
  trial->microbatches =
      checked_training_product(trial->attempts, original.microbatches / original.attempts);
  trial->unused_tail = 0;
  const auto length = checked_training_product(trial->microbatches, batch);
  subset->draw_keys.reserve(length);
  subset->image_indices.reserve(length);
  subset->microbatch_keys.reserve(trial->microbatches);
  for (std::size_t i = 0; i < trial->microbatches; ++i) {
    const auto index = i % original.microbatches;
    const auto draw = original.schedule->draw_range(index, batch, 0, batch);
    if (!draw)
      throw std::invalid_argument("missing training calibration draw");
    subset->draw_keys.append_range(draw->global.draw_keys);
    subset->image_indices.append_range(draw->global.image_indices);
    subset->microbatch_keys.push_back(original.schedule->microbatch_keys.at(index));
  }
  trial->schedule = std::move(subset);
  return trial;
}

TrainingBatchTrial::TrainingBatchTrial(const TrainRequest& request, const DistributedContext& group)
    : request_(request), group_(group) {
  if (request.distributed_rank != group.rank ||
      TrainingWorkerRole(request, group.rank).world_size() != group.world_size)
    throw std::invalid_argument("training calibration group differs from launch");
  // Start each isolated vector with only live allocations and shared arenas.
  c10::cuda::CUDACachingAllocator::emptyCache();
  distributed_barrier(group_);
  baseline_ = device_memory().first;
  distributed_barrier(group_);
  c10::cuda::CUDACachingAllocator::resetPeakStats(tc::checked_device_index(request.device_id));
}

void TrainingBatchTrial::local_ready() {
  // The optimizer stream has joined every admitted lane at this point.
  // Mark readiness before joining the final cross-rank gradient handoff.
  ready_.record(tc::getCurrentCUDAStream(tc::checked_device_index(request_.device_id)));
  marked_ = true;
}

void TrainingBatchTrial::sample_memory() {
  const auto [used, total] = device_memory();
  if (physical_total_ && total != physical_total_)
    throw std::runtime_error("training device capacity changed during calibration");
  physical_peak_ = std::max(physical_peak_, used);
  physical_total_ = total;
}

void TrainingBatchTrial::measure(std::function_ref<void()> attempt,
                                 std::function_ref<void()> after_warmup) {
  if (physical_total_)
    throw std::logic_error("batch trial already sampled");
  const auto stream = tc::getCurrentCUDAStream(tc::checked_device_index(request_.device_id));
  for (std::size_t window = 0; window <= elapsed_.size(); ++window) {
    distributed_barrier(group_);
    marked_ = false;
    const auto begin = Clock::now();
    start_.record(stream);
    attempt();
    gpu::ensure_cuda_ok(cudaStreamSynchronize(stream.stream()),
                        "drain calibration optimizer and EMA");
    if (!marked_)
      throw std::logic_error("missing calibration completion mark");
    if (window) {
      elapsed_[window - 1] = std::chrono::duration<double>(Clock::now() - begin).count();
      input_and_compute_[window - 1] = start_.elapsed_time(ready_) * .001;
    }
    // Run periodic exchange and warm validation outside the timed windows.
    // Every rank enters the same turn and retains its resources while peers
    // sample the shared device, including a rank with an empty draw.
    if (!window)
      after_warmup();
    distributed_barrier(group_);
    sample_memory();
  }
}

void TrainingBatchTrial::finish(int workers) {
  if (workers <= 0 || workers_ || !physical_total_)
    throw std::logic_error("invalid training calibration completion");
  distributed_barrier(group_);
  sample_memory();
  // Read while replicas, all trajectories, optimizer and admission pools
  // are still jointly resident. Only unobserved transient excess is additive.
  const auto stats =
      c10::cuda::CUDACachingAllocator::getDeviceStats(tc::checked_device_index(request_.device_id));
  const auto& reserved =
      stats.reserved_bytes[static_cast<std::size_t>(c10::CachingAllocator::StatType::AGGREGATE)];
  if (reserved.peak <= 0 || reserved.current < 0 || reserved.peak < reserved.current)
    throw std::runtime_error("missing training allocator high water");
  transient_peak_ = static_cast<std::uint64_t>(reserved.peak - reserved.current);
  workers_ = workers;
  // Prevent an early rank from destroying a test owner or releasing the
  // cohort before the other worker on that card has read the same peak.
  distributed_barrier(group_);
}

TrainingBatchMeasurement TrainingBatchTrial::result(Clock::time_point deadline) const {
  if (!workers_)
    throw std::logic_error("missing batch calibration observations");
  constexpr std::size_t base = 2 * kMeasuredBatchWindows;
  constexpr std::size_t fields = base + ContributionPacket::size;
  auto host = torch::zeros({group_.world_size, static_cast<int64_t>(fields)}, torch::kDouble);
  auto* row = host[group_.rank].data_ptr<double>();
  std::ranges::copy(elapsed_, row);
  std::ranges::copy(input_and_compute_, row + kMeasuredBatchWindows);
  const BatchContribution contribution{.peak = exact_count(physical_peak_),
                                       .total = exact_count(physical_total_),
                                       .transient = exact_count(transient_peak_),
                                       .deadline = Clock::now() >= deadline ? 1. : 0.,
                                       .baseline = exact_count(baseline_),
                                       .reserve = exact_count(additional_reserve(request_)),
                                       .workers = static_cast<double>(workers_)};
  ContributionPacket::visit(
      [&]<auto Member, std::size_t Slot> { row[base + Slot] = contribution.*Member; });
  auto observations = host.to(tc::cuda_device(request_.device_id));
  distributed_all_reduce_tensor(group_, observations);
  host = observations.cpu();
  const TrainingWorkerRole local(request_, group_.rank);
  TrainingBatchMeasurement measurement;
  measurement.elapsed.resize(group_.world_size);
  measurement.input_and_compute.resize(group_.world_size);
  measurement.grant.card_peak_bytes.resize(local.card_count());
  measurement.grant.rank_workers.reserve(group_.world_size);
  measurement.grant.card_baseline_bytes.resize(local.card_count(),
                                               std::numeric_limits<std::uint64_t>::max());
  std::array<std::uint64_t, kMaximumTrainingDevices> transient{}, capacity{}, reserve{};
  for (int i = 0; i < group_.world_size; ++i) {
    const auto* data = host[i].const_data_ptr<double>();
    std::copy_n(data, kMeasuredBatchWindows, measurement.elapsed[i].begin());
    std::copy_n(data + kMeasuredBatchWindows, kMeasuredBatchWindows,
                measurement.input_and_compute[i].begin());
    const auto values = ContributionPacket::load(data + base);
    const auto card = TrainingWorkerRole(request_, i).card();
    auto& peak = measurement.grant.card_peak_bytes[card];
    peak = std::max(peak, measured_count(values.peak));
    const auto total = measured_count(values.total);
    if (!total || (capacity[card] && capacity[card] != total))
      throw std::runtime_error("inconsistent training GPU capacity");
    capacity[card] = total;
    auto& baseline = measurement.grant.card_baseline_bytes[card];
    baseline = std::min(baseline, measured_count(values.baseline));
    reserve[card] = std::max(reserve[card], measured_count(values.reserve));
    transient[card] = common::math::checked_add(transient[card], measured_count(values.transient),
                                                "training transient peak overflow");
    measurement.grant.rank_workers.push_back(common::math::checked_cast<int>(
        measured_count(values.workers), "training worker capacity exceeds range"));
    if (values.deadline != 0. && values.deadline != 1.)
      throw std::runtime_error("invalid training calibration deadline");
    measurement.deadline |= values.deadline != 0.;
  }
  for (int card = 0; card < local.card_count(); ++card) {
    auto& peak = measurement.grant.card_peak_bytes[card];
    peak = common::math::checked_add(peak, transient[card], "training joint peak overflow");
    const auto baseline = measurement.grant.card_baseline_bytes[card];
    measurement.feasible &= training_memory_fits(baseline, capacity[card], reserve[card],
                                                 incremental_demand(peak, baseline));
  }
  return measurement;
}

void with_preserved_training_generators(int device, std::function_ref<void()> work) {
  auto cpu = at::detail::getDefaultCPUGenerator();
  auto cuda = at::cuda::detail::getDefaultCUDAGenerator(tc::checked_device_index(device));
  const auto cpu_state = cpu.get_state();
  const auto cuda_state = cuda.get_state();
  const auto restore = [&] {
    cpu.set_state(cpu_state);
    cuda.set_state(cuda_state);
  };
  try {
    work();
  } catch (...) {
    restore();
    throw;
  }
  restore();
}

TrainingBatchAdmission calibrate_training_batches(
    const TrainRequest& request, const TrainingBatchPartition& initial,
    const DistributedContext& group,
    std::function_ref<void(const TrainRequest&, const TrainingBatchPartition&, TrainingBatchTrial&)>
        run) {
  const auto deadline = Clock::now() + maximum_duration;
  auto admitted = search_training_batches(
      request, initial,
      [&](const TrainRequest& candidate, const TrainingBatchPartition& partition) {
        TrainingBatchMeasurement sample;
        with_preserved_training_generators(request.device_id, [&] {
          agree_training_request(group, candidate);
          TrainingBatchTrial trial(candidate, group);
          run(candidate, partition, trial);
          distributed_barrier(group);
          sample = trial.result(deadline);
        });
        return sample;
      });
  c10::cuda::CUDACachingAllocator::emptyCache();
  distributed_barrier(group);
  return admitted;
}

bool training_memory_fits(std::uint64_t used, std::uint64_t total, std::uint64_t reserve,
                          std::uint64_t demand, std::uint64_t resident) noexcept {
  // Only the increase in this cohort's own reserved storage is credited.
  // External occupancy and the shared arena are already in physical use.
  return used <= total && reserve <= total - used &&
         demand - std::min(demand, resident) <= total - used - reserve;
}

std::uint64_t training_allocator_residency(int device) {
  const auto stats =
      c10::cuda::CUDACachingAllocator::getDeviceStats(tc::checked_device_index(device));
  const auto current =
      stats.reserved_bytes[static_cast<std::size_t>(c10::CachingAllocator::StatType::AGGREGATE)]
          .current;
  if (current < 0)
    throw std::runtime_error("invalid training allocator residency");
  return static_cast<std::uint64_t>(current);
}

void require_training_memory_grant(const TrainRequest& request, const DistributedContext& group,
                                   const TrainingBatchGrant& grant,
                                   std::uint64_t baseline_reserved) {
  const TrainingWorkerRole role(request, group.rank);
  const auto& peaks = grant.card_peak_bytes;
  if (peaks.size() != static_cast<std::size_t>(role.card_count()) ||
      grant.card_baseline_bytes.size() != peaks.size())
    throw std::invalid_argument("incomplete joint training grant");
  distributed_barrier(group);
  const auto reserved = training_allocator_residency(request.device_id);
  auto host = torch::zeros({role.card_count()}, torch::kDouble);
  host[role.card()].fill_(exact_count(reserved - std::min(reserved, baseline_reserved)));
  auto resident = host.to(tc::cuda_device(request.device_id));
  distributed_all_reduce_tensor(group, resident);
  const auto allocated = measured_count(resident[role.card()].item<double>());
  const auto [current, total] = device_memory();
  const auto peak = peaks[role.card()], baseline = grant.card_baseline_bytes[role.card()];
  if (!training_memory_fits(current, total, additional_reserve(request),
                            incremental_demand(peak, baseline), allocated))
    throw std::runtime_error("training batch cannot retain GPU desktop and source reserves");
  // The complete grant was agreed before allocation. Both physical checks
  // must still succeed on every card before any rank advances.
  distributed_barrier(group);
}
}  // namespace mmltk::backend::models::rfdetr::detail
