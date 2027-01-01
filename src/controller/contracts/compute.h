#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include "common/types/generation.h"
#include "application_boundary.h"
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include "mmltk/frameworks/reflection/materializer.h"
#include "workflow/workflows.h"
#include "workflow/workflow_output.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::contracts {
/// Byte limit for a worker's progress status text.
inline constexpr std::size_t kComputeStatusCapacity = std::size_t{4U} * 1024U;
/// Byte limit for diagnostic detail carried by a compute result.
inline constexpr std::size_t kComputeErrorCapacity = std::size_t{4U} * 1024U;
/// Maximum byte length of an output location exposed to the UI.
inline constexpr std::size_t kComputePathCapacity = std::size_t{4U} * 1024U;

/// Check the supplied byte bound, including the exact limit.
[[nodiscard]] inline bool valid_compute_text(const std::string_view value,
                                             const std::size_t capacity) noexcept {
  return value.size() <= capacity;
}

/// Copy as many leading diagnostic bytes as fit in a compute result.
[[nodiscard]] inline std::string bounded_compute_error(const std::string_view value) {
  return std::string{value.substr(0U, kComputeErrorCapacity)};
}

/// Copy the output location up to the path byte limit.
[[nodiscard]] inline std::string bounded_compute_output(const std::string_view value) {
  return std::string{value.substr(0U, kComputePathCapacity)};
}
/// Lifecycle states shared by compute controllers and their worker reports.
enum class ComputeOperationOutcome : std::uint8_t {
  /// No operation has been started or reported.
  Idle,
  /// Work has started and may still report progress.
  Running,
  /// The operation completed and may provide an output location.
  Succeeded,
  /// The operation failed and may explain the failure.
  Failed,
  /// The worker stopped without publishing output or error text.
  Cancelled,
  /// Stop has been requested but the worker has yet to settle.
  CancellationRequested,
  /// The operation was declined and may provide a reason.
  Refused
};

/// Operation disposition and counters retained for display across worker transitions.
struct ComputeTerminal final {
  /// Determines whether output or diagnostic detail may accompany the report.
  ComputeOperationOutcome outcome = ComputeOperationOutcome::Idle;
  /// Identity of the operation that produced the result.
  std::uint64_t generation = 0U;
  /// Work units finished by the time this result was produced.
  std::uint64_t completed = 0U;
  /// Optional output location on successful completion.
  MMLTK_MAX_BYTES(kComputePathCapacity) std::string output;
  /// Bounded status or failure explanation associated with the disposition.
  MMLTK_MAX_BYTES(kComputeErrorCapacity) std::string detail;

  /// Accept only final worker outcomes with bounded text and the corresponding payload.
  [[nodiscard]] bool valid_worker_terminal() const noexcept {
    if (!valid_compute_text(output, kComputePathCapacity) ||
        !valid_compute_text(detail, kComputeErrorCapacity))
      return false;
    switch (outcome) {
      case ComputeOperationOutcome::Succeeded:
        return detail.empty();
      case ComputeOperationOutcome::Failed:
      case ComputeOperationOutcome::Refused:
        return output.empty();
      case ComputeOperationOutcome::Cancelled:
        return output.empty() && detail.empty();
      case ComputeOperationOutcome::Idle:
      case ComputeOperationOutcome::Running:
      case ComputeOperationOutcome::CancellationRequested:
        return false;
    }
    return false;
  }

  /// Compare the operation identity, disposition, completed count and both strings.
  bool operator==(const ComputeTerminal&) const = default;
};

/// Construct the complete public result, copying and byte-limiting both strings consistently for
/// every caller. Use this construction boundary to keep initialization and byte limits consistent
/// across systems.
[[nodiscard]] inline ComputeTerminal make_compute_terminal(const ComputeOperationOutcome outcome,
                                                           const std::uint64_t generation = 0U,
                                                           const std::uint64_t completed = 0U,
                                                           const std::string_view output = {},
                                                           const std::string_view detail = {}) {
  return {.outcome = outcome,
          .generation = generation,
          .completed = completed,
          .output = bounded_compute_output(output),
          .detail = bounded_compute_error(detail)};
}

/// Report the standard exception message or use the fallback for missing and nonstandard
/// exceptions.
[[nodiscard]] inline ComputeTerminal compute_failure_terminal(const std::exception_ptr failure,
                                                              const std::string_view fallback) {
  try {
    if (failure)
      std::rethrow_exception(failure);
  } catch (const std::exception& error) {
    return make_compute_terminal(ComputeOperationOutcome::Failed, 0U, 0U, {}, error.what());
  } catch (...) {
  }
  return make_compute_terminal(ComputeOperationOutcome::Failed, 0U, 0U, {}, fallback);
}

/// Ordered snapshot of work performed by an active compute worker.
struct ComputeProgress final {
  /// Nonzero update number that must advance within an operation.
  std::uint64_t sequence = 0U;
  /// Work units already processed.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Completed}]] std::uint64_t completed = 0U;
  /// Expected units of work. Zero indicates no known upper bound.
  [[= reflection::ProgressField{reflection::ProgressFieldSemantic::Total}]] std::uint64_t total =
      0U;
  /// Bounded worker message identifying the current stage or status.
  [[= reflection::ProgressField{reflection::ProgressFieldSemantic::StageOrStatus}]] MMLTK_MAX_BYTES(
      kComputeStatusCapacity) std::string status;

  /// Check sequence, message length and completed work against any known total.
  [[nodiscard]] bool valid() const noexcept {
    return sequence != 0U && valid_compute_text(status, kComputeStatusCapacity) &&
           (total == 0U || completed <= total);
  }

  /// Compare update order, counts and displayed status.
  bool operator==(const ComputeProgress&) const = default;
};

/// Accept a valid update only when it is newer than the caller's sequence frontier.
[[nodiscard]] inline bool compute_progress_follows(const ComputeProgress& value,
                                                   const std::uint64_t sequence_frontier) noexcept {
  return value.valid() && value.sequence > sequence_frontier;
}

/// Controller-owned compute snapshot combining progress, disposition and workflow output facts.
struct ComputeUiState final {
  /// Highest generation started. Infrastructure failure can leave an older result without allowing
  /// identity reuse.
  std::uint64_t generation_frontier = 0U;
  /// Whether a worker completion is still outstanding.
  [[= reflection::OperationStateField{reflection::OperationStateSemantic::Active}]] bool active =
      false;
  /// Latest accepted update within the current operation.
  [[= reflection::OperationStateField{
    reflection::OperationStateSemantic::Progress}]] ComputeProgress progress{};
  /// Current disposition or most recent retained result.
  [[= reflection::OperationStateField{
    reflection::OperationStateSemantic::Terminal}]] ComputeTerminal terminal{};
  /// Workflow-specific paths and facts associated with this run.
  WorkflowOutputFacts output{};
  /// Compare the full compute snapshot, including the generation frontier and outputs.
  bool operator==(const ComputeUiState&) const = default;
};

/// Return the next unused generation or throw on exhaustion. The caller owns admission, locking and
/// publication. The caller owns admission, locking and publication.
[[nodiscard]] inline std::uint64_t next_compute_operation(
    const ComputeUiState& state, const char* exhausted = "compute operation generation exhausted") {
  const auto next = common::types::next_generation(state.generation_frontier);
  if (!next)
    throw FailedError(exhausted);
  return *next;
}

/// Start the supplied generation with bounded detail, clearing prior progress and output.
inline void begin_compute(ComputeUiState& state, std::uint64_t generation,
                          std::string_view detail = {}) {
  auto terminal =
      make_compute_terminal(ComputeOperationOutcome::Running, generation, 0U, {}, detail);
  state.generation_frontier = generation;
  state.active = true;
  state.progress = {};
  state.output = {};
  state.terminal = std::move(terminal);
}

/// Mark an active operation as awaiting cancellation without ending it.
inline void cancel_compute(ComputeUiState& state) {
  if (state.active)
    state.terminal = make_compute_terminal(ComputeOperationOutcome::CancellationRequested,
                                           state.generation_frontier);
}

/// Install newer valid progress only while active. The first running update clears startup detail.
[[nodiscard]] inline bool advance_compute(ComputeUiState& state, const ComputeProgress& progress) {
  if (!state.active || !compute_progress_follows(progress, state.progress.sequence))
    return false;
  state.progress = progress;
  if (state.terminal.outcome == ComputeOperationOutcome::Running)
    state.terminal.detail.clear();
  return true;
}

/// Stamp the result with the current generation and end active work, retaining progress.
inline void complete_compute(ComputeUiState& state, ComputeTerminal terminal) {
  terminal.generation = state.generation_frontier;
  state.active = false;
  state.terminal = std::move(terminal);
}
MMLTK_REFLECT_FIELDS(ComputeTerminal)
MMLTK_REFLECT_FIELDS(ComputeProgress)
MMLTK_REFLECT_FIELDS(ComputeUiState)
MMLTK_REFLECT_ENUM(ComputeOperationOutcome)
}  // namespace mmltk::controller::contracts
