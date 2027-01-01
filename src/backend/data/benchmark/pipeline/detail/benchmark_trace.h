#pragma once  // backend.data private implementation boundary
#include "backend/data/compiler/execution/detail/compile_observation.h"
#include "backend/data/compile_trace_selection.h"
#include "backend/data/compiler/execution/detail/compile_execution_observer.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <concepts>
#include <cstdint>
#include <exception>
#include <functional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <nlohmann/json.hpp>

namespace mmltk::backend::data::detail {
struct CompileAdmissionObservation;
struct CompileExecutionSnapshot;
}  // namespace mmltk::backend::data::detail

namespace mmltk::backend::data::benchmark_internal {
/// Delivers borrowed JSON diagnostics with null indicating payload construction failure.
using BenchmarkTraceSink = CompileTraceSink<const nlohmann::json&>;
/// Subscribes only to selected execution observations and borrows the reservation event name for
/// the observer lifetime.
[[nodiscard]] detail::CompileExecutionObserver observe_compile_execution(
    const BenchmarkTraceSink&, std::string_view reservation_event = "benchmark.resource.wait");
/// Emits a selected execution snapshot or detailed reservation record without propagating
/// diagnostic errors.
void trace_compile_execution(const BenchmarkTraceSink&, std::string_view,
                             const detail::CompileExecutionSnapshot&) noexcept;

/// Copies reflected observation values into a JSON object keyed by materialized member names.
template <class Observation>
[[nodiscard]] nlohmann::json benchmark_observation_fields(const Observation& observation) {
  nlohmann::json result = nlohmann::json::object();
  mmltk::frameworks::reflection::visit_materialized_members<Observation>(
      [&]<class Declaration>(const auto& field) {
        result[field.member_name] = observation.*Declaration::pointer;
      });
  return result;
}

/// Flattens requested resources into the admission record using the established byte, window and
/// class field names.
[[nodiscard]] nlohmann::json benchmark_observation_fields(
    const detail::CompileAdmissionObservation&);

/// Builds selected fields synchronously, sends null on construction failure and never retries a
/// throwing sink.
template <class Builder>
  requires std::invocable<Builder> &&
           std::convertible_to<std::invoke_result_t<Builder>, nlohmann::json>
inline void trace_benchmark_event(const BenchmarkTraceSink& sink, const std::string_view event,
                                  Builder&& fields) noexcept {
  if (!sink.accepts(event)) {
    return;
  }
  nlohmann::json payload;
  try {
    payload = std::invoke(std::forward<Builder>(fields));
  } catch (...) {
    // Forward one failure indication, separately from sink delivery.
    payload = nullptr;
  }
  try {
    sink(event, payload);
  } catch (...) {
    // A sink may have delivered before throwing. Never retry it.
  }
}

/// Defers evaluation of field expressions until the synchronous trace builder passes event
/// selection.
#define MMLTK_BENCHMARK_TRACE(sink, event, ...)                      \
  ::mmltk::backend::data::benchmark_internal::trace_benchmark_event( \
      (sink), (event), [&] { return ::nlohmann::json::object({__VA_ARGS__}); })
/// Classifies measured benchmark operations for paired cost events.
enum class BenchmarkCostKind : std::uint8_t {
  /// Attributes time spent waiting for physical image work.
  PhysicalWait,
  /// Measures the join of outstanding recovery operations.
  RecoveryDrain,
  /// Attributes time to collecting source components.
  ComponentGather,
  /// Measures finalization of the acquired inventory.
  InventorySeal,
  /// Attributes time to choosing the output membership.
  Selection
};

/// Pairs optional cost events around a scope and flags completion during exception unwinding.
template <class Fields>
class BenchmarkCostSpan final {
  /// Borrows the trace destination through the last possible completion report.
  const BenchmarkTraceSink& sink_;
  /// Identifies the measured operation in both events.
  BenchmarkCostKind kind_;
  /// Owns the deferred field builder whose captures must remain valid through reporting.
  Fields fields_;
  /// Tracks elapsed nanoseconds only when completion is selected.
  detail::CompileObservationClock clock_;
  /// Captures the entry exception depth for detecting stack unwinding.
  int exceptions_ = 0;
  /// Prevents a second completion report after explicit finish.
  bool finished_ = false;

  /// Adds the span address, operation, elapsed nanoseconds and failure flag to selected fields.
  void report(std::string_view event, bool failed) noexcept {
    trace_benchmark_event(sink_, event, [&] {
      auto value = fields_();
      value["kind"] = kind_;
      value["span_id"] = reinterpret_cast<std::uintptr_t>(this);
      value["duration_ns"] = clock_.elapsed();
      value["failed"] = failed;
      return value;
    });
  }

public:
  /// Borrows the sink and stores the field builder, reporting entry only when selected.
  BenchmarkCostSpan(const BenchmarkTraceSink& sink, BenchmarkCostKind kind, Fields fields)
      : sink_(sink),
        kind_(kind),
        fields_(std::move(fields)),
        clock_(sink.accepts("benchmark.cost.completed")) {
    if (sink_.accepts("benchmark.cost.started") || sink_.accepts("benchmark.cost.completed")) {
      exceptions_ = std::uncaught_exceptions();
      report("benchmark.cost.started", false);
    }
  }

  /// Finishes any still-open measurement on scope exit.
  ~BenchmarkCostSpan() { finish(); }

  /// Prevents copying a live span with an address-based correlation identifier.
  BenchmarkCostSpan(const BenchmarkCostSpan&) = delete;
  /// Keeps the measurement tied to its original start event.
  BenchmarkCostSpan& operator=(const BenchmarkCostSpan&) = delete;

  /// Reports completion at most once and marks newly unwinding exceptions as failures.
  void finish() noexcept {
    if (!sink_.accepts("benchmark.cost.completed") || finished_)
      return;
    finished_ = true;
    report("benchmark.cost.completed", std::uncaught_exceptions() > exceptions_);
  }
};
}  // namespace mmltk::backend::data::benchmark_internal
