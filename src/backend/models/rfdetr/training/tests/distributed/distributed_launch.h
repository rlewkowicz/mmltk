#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include "backend/models/rfdetr/training/distributed/detail/training_collective.h"
#include <filesystem>
#include <functional>
#include <future>
#include <span>
#include <stop_token>
#include <exception>
#include <string>
#include <vector>
#include "frameworks/process/subprocess_utils.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"

namespace mmltk::backend::models::rfdetr::testsupport {
enum class FailureMode {
  Stale,
  Withhold,
  Death,
  Stall,
  Blocked,
  Setup
};

struct Fault final {
  FailureMode mode;
  detail::CardPhase phase;
  std::atomic<bool> injected{};
};

struct WorkerResult final : frameworks::process::CapturedChildProcessResult {
  int pid{};
  bool retired{};
  std::string cause;
  std::chrono::nanoseconds blocked_for{};
  int assigned_device{-1};
};

using Workers = std::vector<std::future<WorkerResult>>;
inline constexpr char kScratchRun[] = "scratch-run";
inline constexpr char kSupervisionRun[] = "supervision-run";
inline constexpr char kQualityRun[] = "quality-run";
inline constexpr char kBalanceRun[] = "balance-run";
inline constexpr char kNormalizationRun[] = "normalization-run";
[[nodiscard]] std::array<int, 2> selected_devices();
void visit_distributed_results(Workers&, std::span<const int> devices,
                               std::function_ref<void(std::size_t, WorkerResult&)> visit);
// Consume all outcomes before admitting any files, retaining the originating
// failure and each borrowed device's physical retirement proof.
[[noreturn]] void abort_worker_setup(std::exception_ptr, std::stop_source&, Workers&,
                                     std::span<const int> devices);
void require_successful_workers(Workers&, std::span<const int> devices);
// Explicit order controls child creation. Futures are always indexed by rank.
[[nodiscard]] Workers start_distributed_workers(const std::filesystem::path&, TrainRequest,
                                                const std::string&,
                                                std::span<const int> launch_order,
                                                Fault* fault = nullptr,
                                                std::stop_source cancellation = {});
[[nodiscard]] Workers start_distributed_workers(
    const std::filesystem::path&, const std::array<int, 2>&, const std::string&,
    bool paired = false, TrainingTransport selected = TrainingTransport::Ordinary,
    Fault* fault = nullptr);
}  // namespace mmltk::backend::models::rfdetr::testsupport
