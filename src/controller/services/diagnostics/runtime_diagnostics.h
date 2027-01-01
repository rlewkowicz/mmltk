#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include "controller/contracts/diagnostic_context.h"
#include "diagnostics_client.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller::services {
/// Structured runtime observation borrowing all text until synchronous encoding completes.
struct RuntimeDiagnosticFact final {
  /// Registered diagnostic domain responsible for the event.
  contracts::DiagnosticOwner owner = contracts::DiagnosticOwner::BrowserRuntime;
  /// Event spelling limited to 96 ASCII letters, digits, dots or underscores.
  std::string_view event;
  /// Optional actor name following the event spelling rules.
  std::string_view participant{};
  /// Owner-defined operation or generation number.
  std::uint64_t sequence = 0U;
  /// Primary numeric measurement interpreted by the event.
  std::uint64_t value = 0U;
  /// Supplementary event-specific numeric measurement.
  std::uint64_t detail = 0U;
  /// GPU ordinal or negative when unspecified.
  std::int64_t device = -1;
  /// Structured source, resource and timing provenance.
  contracts::DiagnosticContext context{};
  /// Borrow up to 1024 bytes of text, allowing 4096 for designated Explore image events and
  /// training worker failures.
  std::string_view message{};
};
MMLTK_REFLECT_FIELDS(RuntimeDiagnosticFact)
/// Choose how admission or encoding failures affect diagnostic output.
enum class RuntimeDiagnosticDelivery : std::uint8_t {
  /// Allow rejected observations without failing the entire trace.
  BestEffort,
  /// Require a background writer and surface lost observations as delivery failures.
  Complete
};
class RuntimeDiagnostics;

/// Optional trace capability sharing private producer state across worker copies. Only the shared
/// state controls producer lifetime.
class RuntimeDiagnosticTarget final {
public:
  /// Create a disabled target that skips fact collection.
  RuntimeDiagnosticTarget() noexcept = default;
  /// Check shared state and current client enablement.
  [[nodiscard]] bool valid() const noexcept;
  /// Require both an enabled target and explicit sampling permission.
  [[nodiscard]] bool pixel_probes_enabled() const noexcept;

  /// Deliver one observation through the standard runtime encoder.
  void operator()(RuntimeDiagnosticFact fact) const noexcept { write(fact); }

  /// Invoke the fact factory only after obtaining an enabled operation.
  template <class Factory>
  void Emit(Factory&& factory) const noexcept {
    auto make_fact = [&]() -> RuntimeDiagnosticFact {
      return std::forward<Factory>(factory)();
    };
    emit(&make_fact, [](void* context) { return (*static_cast<decltype(make_fact)*>(context))(); });
  }

  /// Record participant, generation, GPU ordinal, rank and participant count.
  void EmitGpuExecution(contracts::DiagnosticOwner owner, std::string_view participant,
                        std::uint64_t generation, int device, std::uint64_t rank = 0U,
                        std::uint64_t count = 1U) const noexcept;
  /// Encode and submit one observation under the configured delivery policy.
  void write(RuntimeDiagnosticFact fact) const noexcept;
  /// Borrow and submit up to one queue of observations as an atomic batch.
  void write_batch(std::span<const RuntimeDiagnosticFact> facts) const noexcept;
  /// Use the reserved final slot to seal admission without waiting for ordinary capacity, failing
  /// delivery if another required operation remains active.
  void write_required(RuntimeDiagnosticFact fact) const noexcept;
  /// Submit named browser telemetry with object-valued wire fields.
  void write_browser_event(
      std::string_view event,
      const mmltk::frameworks::serialization::wire::Value& fields) const noexcept;
  /// Check whether benchmark trace collection should run.
  [[nodiscard]] bool benchmark_trace_enabled() const noexcept;
  /// Encode a named benchmark event with validated single-line JSON object fields.
  void write_benchmark_trace(std::string_view event, std::string_view json_fields) const noexcept;

private:
  /// Synchronously build one fact from a borrowed caller context.
  using FactFactory = RuntimeDiagnosticFact (*)(void*);
  /// Invoke a type-erased factory under the shared admission policy.
  void emit(void* context, FactFactory factory) const noexcept;
  struct State;

  /// Share the configured producer state with a worker.
  explicit RuntimeDiagnosticTarget(std::shared_ptr<State> state) noexcept
      : state_(std::move(state)) {}

  /// Shared policy and weak producer capability retained across target copies.
  std::shared_ptr<State> state_;
  friend class RuntimeDiagnostics;
};

/// Format runtime JSONL for the application’s bounded client and skip collection and encoding when
/// disabled.
class RuntimeDiagnostics final {
public:
  /// Configure delivery and optional pixel diagnostics, throwing when complete mode lacks an
  /// enabled background writer.
  explicit RuntimeDiagnostics(
      DiagnosticsProducer producer, bool pixel_probes = false,
      RuntimeDiagnosticDelivery delivery = RuntimeDiagnosticDelivery::BestEffort);
  /// Return a shared worker target or an empty target while disabled.
  [[nodiscard]] RuntimeDiagnosticTarget target() noexcept;
  /// Report one runtime observation when the producer is enabled.
  void write(RuntimeDiagnosticFact fact) noexcept;

private:
  /// Shared encoding configuration owned jointly with issued targets.
  std::shared_ptr<RuntimeDiagnosticTarget::State> state_;
};
}  // namespace mmltk::controller::services
