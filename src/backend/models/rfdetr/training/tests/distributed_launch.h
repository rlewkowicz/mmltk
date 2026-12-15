#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include "src/backend/models/rfdetr/training/detail/training_card_exchange.h"
#include <filesystem>
#include <functional>
#include <future>
#include <span>
#include <string>
#include <vector>
#include "src/frameworks/process/subprocess_utils.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::backend::models::rfdetr::testsupport {
enum class FailureMode {Stale,Withhold,Death,Stall,Blocked};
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
};
using Workers=std::vector<std::future<WorkerResult>>;
inline constexpr char kScratchRun[] = "scratch-run";
inline constexpr char kSupervisionRun[] = "supervision-run";
[[nodiscard]] std::array<int,2> selected_devices(int count);
void visit_distributed_results(Workers&, std::span<const int> devices, std::function_ref<void(std::size_t, WorkerResult&)> visit);
// Explicit order controls child creation. Futures are always indexed by rank.
[[nodiscard]] Workers start_distributed_workers(const std::filesystem::path&, TrainRequest, const std::string&, std::span<const int> launch_order, Fault* fault = nullptr);
[[nodiscard]] Workers start_distributed_workers(const std::filesystem::path&,const std::array<int,2>&,const std::string&,
                                               bool paired=false,TrainingTransport selected=TrainingTransport::Ordinary,Fault* fault=nullptr);
}  // namespace mmltk::backend::models::rfdetr::testsupport
