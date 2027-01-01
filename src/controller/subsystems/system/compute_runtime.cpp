#include "compute_runtime.h"
#include "controller/runtime/local_run.h"
#include "controller/contracts/application_boundary.h"
#include <exception>
#include <stdexcept>

namespace mmltk::controller {
DirectComputeConfiguration resolve_compute_configuration(int device, int numa_node) {
  if (device < 0)
    throw contracts::UnavailableError("selected CUDA device is unavailable");
  try {
    return {mmltk::frameworks::gpu::resolve_device_execution(
                device, mmltk::common::system::NumaTopology::Capture(), numa_node),
            numa_node};
  } catch (const std::exception& error) {
    throw contracts::UnavailableError("selected CUDA GPU " + std::to_string(device) +
                                      " is unavailable: " + error.what());
  }
}

std::optional<mmltk::common::system::ExecutionPolicyRequest>
DirectComputeConfiguration::worker_policy() const {
  if (!execution)
    return std::nullopt;
  return mmltk::common::system::ExecutionPolicyRequest::compute_group(execution->placement);
}

void require_compute_idle(const direct::LocalRun& run) {
  if (run.active())
    throw contracts::BusyError("compute operation is active");
}

contracts::ComputeUiState stop_compute(direct::LocalRun& run, std::mutex& mutex,
                                       contracts::ComputeUiState& state) noexcept {
  return run.Cancel(
      mutex,
      [&state](bool) {
        contracts::cancel_compute(state);
        return true;
      },
      [&state] { return state; }, &contracts::ComputeUiState::generation_frontier);
}

std::optional<contracts::ComputeUiState> observe_compute_progress(
    std::mutex& mutex, contracts::ComputeUiState& state,
    const contracts::ComputeProgress& progress) {
  std::scoped_lock lock(mutex);
  if (!contracts::advance_compute(state, progress))
    return std::nullopt;
  return state;
}

void stamp_execution(backend::models::rfdetr::ExecutionFacts& facts, std::uint64_t revision,
                     std::uint64_t generation) noexcept {
  facts.settings_revision = revision;
  facts.operation_generation = generation;
}

bool admit_execution_facts(const contracts::ComputeUiState& state, std::uint64_t generation,
                           backend::models::rfdetr::ExecutionFacts& installed,
                           backend::models::rfdetr::ExecutionFacts admitted, const char* conflict) {
  if (!state.active || state.generation_frontier != generation)
    return false;
  stamp_execution(admitted, installed.settings_revision, generation);
  if (installed.admitted_capacity) {
    if (installed != admitted)
      throw std::logic_error(conflict);
    return false;
  }
  installed = admitted;
  return true;
}

contracts::ComputeTerminal run_checked_compute(
    const std::function_ref<contracts::ComputeTerminal(const ComputeProgressSink&)> work,
    const std::function_ref<void(const contracts::ComputeProgress&)> progress) {
  direct::ProgressValidation validation;
  try {
    const ComputeProgressSink checked_progress = [&](const contracts::ComputeProgress& value) {
      if (validation.Accept(value))
        progress(value);
    };
    auto terminal = work(checked_progress);
    if (validation.invalid() || !terminal.valid_worker_terminal())
      throw std::runtime_error("compute runtime returned an invalid terminal");
    return terminal;
  } catch (...) {
    return contracts::compute_failure_terminal(std::current_exception(), "compute runtime failed");
  }
}
}  // namespace mmltk::controller
