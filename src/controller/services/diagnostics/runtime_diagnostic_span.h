#pragma once
#include <chrono>
#include <atomic>
#include <cstdint>
#include <exception>
#include "common/types/generation.h"
#include <optional>
#include <type_traits>
#include <utility>
#include "controller/contracts/diagnostic_context.h"

namespace mmltk::controller::services {
/// Allocates process-local observation identities independent of scheduling and resource custody.
class DiagnosticSpanIds final {
public:
  /// Issue a child link preserving any parent trace, or return empty on exhaustion.
  [[nodiscard]] static contracts::DiagnosticLink Next(
      const contracts::DiagnosticLink parent = {}) noexcept {
    const auto previous = common::types::try_increment_identity(sequence_, 0U);
    if (!previous)
      return {};
    const auto value = *previous + 1U;
    return {.trace_id = parent.trace_id ? parent.trace_id : contracts::DiagnosticTraceId{value},
            .span_id = contracts::DiagnosticSpanId{value},
            .parent_span_id = parent.span_id};
  }

  /// Read the number of links issued by this process.
  [[nodiscard]] static std::uint64_t issued() noexcept {
    return sequence_.load(std::memory_order_relaxed);
  }

private:
  /// Atomic counter shared by every diagnostic span.
  static inline std::atomic<std::uint64_t> sequence_{0U};
};

/// Synchronous observation of paired events without ownership of work or GPU lifetime. The lazy
/// factory supplies begin and end records after sink admission.
template <class Sink, class Fact, class Clock = std::chrono::steady_clock>
class RuntimeDiagnosticSpan final {
  static_assert(noexcept(Clock::now()));
  static_assert(noexcept(std::declval<const Sink&>().valid()));
  static_assert(noexcept(std::declval<const Sink&>()(std::declval<Fact>())));

public:
  /// Create the fact pair only for a valid sink and emit a linked beginning if a span ID is
  /// available.
  template <class Factory>
  RuntimeDiagnosticSpan(Sink sink, Factory&& facts,
                        const contracts::DiagnosticLink parent = {}) noexcept
      : sink_(std::move(sink)) {
    if (!sink_.valid())
      return;
    try {
      auto pair = std::forward<Factory>(facts)();
      pair.first.context.link = DiagnosticSpanIds::Next(parent);
      if (!pair.first.context.link.span_id)
        return;
      pair.first.context.span = {};
      ended_.emplace(std::move(pair.second));
      ended_->context.link = pair.first.context.link;
      exceptions_ = std::uncaught_exceptions();
      started_ = Clock::now();
      sink_(pair.first);
    } catch (...) {
      ended_.reset();
    }
  }

  /// Keep responsibility for the ending observation unique.
  RuntimeDiagnosticSpan(const RuntimeDiagnosticSpan&) = delete;
  /// Prevent replacement of an unfinished span by copying.
  RuntimeDiagnosticSpan& operator=(const RuntimeDiagnosticSpan&) = delete;

  /// Finish outstanding observations as scope exit or exception during unwinding.
  ~RuntimeDiagnosticSpan() noexcept {
    if (!ended_)
      return;
    Finish(std::uncaught_exceptions() > exceptions_ ? contracts::DiagnosticSpanOutcome::Exception
                                                    : contracts::DiagnosticSpanOutcome::ScopeExit);
  }

  /// Emit elapsed nanoseconds and the selected outcome at most once while enabled.
  void Finish(contracts::DiagnosticSpanOutcome outcome =
                  contracts::DiagnosticSpanOutcome::Success) noexcept {
    if (!ended_)
      return;
    if (sink_.valid()) {
      ended_->context.span = {
        .duration_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started_).count()),
        .span_outcome = outcome,
      };
      sink_(*ended_);
    }
    ended_.reset();
  }

  /// Return the active correlation link or empty after completion.
  [[nodiscard]] contracts::DiagnosticLink link() const noexcept {
    return ended_ ? ended_->context.link : contracts::DiagnosticLink{};
  }

  /// Update the ending observation with its original link preserved and mark the span exceptional
  /// if the updater throws.
  template <class Update>
  void FinishWith(Update&& update) noexcept {
    if (!ended_)
      return;
    if (!sink_.valid()) {
      ended_.reset();
      return;
    }
    const auto link = ended_->context.link;
    try {
      std::forward<Update>(update)(*ended_);
      ended_->context.link = link;
    } catch (...) {
      ended_->context.link = link;
      Finish(contracts::DiagnosticSpanOutcome::Exception);
      return;
    }
    Finish();
  }

private:
  /// Retained receiver checked again before ending the observation.
  Sink sink_;
  /// Pending ending fact whose presence marks an active span.
  std::optional<Fact> ended_;
  /// Clock sample used to compute elapsed nanoseconds.
  typename Clock::time_point started_{};
  /// Uncaught exception count at entry for detecting unwinding.
  int exceptions_ = 0;
};
/// Deduce the observed fact from the factory’s ending value.
template <class Sink, class Factory>
RuntimeDiagnosticSpan(Sink, Factory)
    -> RuntimeDiagnosticSpan<Sink, typename std::invoke_result_t<Factory>::second_type>;
/// Deduce the fact type while accepting an explicit parent link.
template <class Sink, class Factory>
RuntimeDiagnosticSpan(Sink, Factory, contracts::DiagnosticLink)
    -> RuntimeDiagnosticSpan<Sink, typename std::invoke_result_t<Factory>::second_type>;
}  // namespace mmltk::controller::services
