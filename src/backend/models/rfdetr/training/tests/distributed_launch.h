#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include "src/backend/models/rfdetr/training/detail/training_card_exchange.h"
#include <filesystem>
#include <future>
#include <string>
#include <vector>
#include "src/frameworks/process/subprocess_utils.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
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
[[nodiscard]] std::array<int,2> selected_devices(int count);
[[nodiscard]] Workers start_distributed_workers(const std::filesystem::path&,const std::array<int,2>&,const std::string&,
                                               bool paired=false,TrainingTransport selected=TrainingTransport::Ordinary,Fault* fault=nullptr);
}  // namespace mmltk::backend::models::rfdetr::testsupport
