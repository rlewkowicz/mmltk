#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <source_location>
#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/io/scoped_fd.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/presentation_system.h"
#include "controller/presentation/visual/visual_source_reader.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "test_support/async/async_test_utils.hpp"
#include "visual_system_fixture.h"

namespace mmltk::controller::visual_test_support {
struct TestPresentationWriterState final {
  std::atomic<std::uint64_t> binding_generation{1U};
  std::atomic_bool advertise_waiting_candidate{false};
  TestPresentationWriterState();
  void SignalReadiness() const;
  void AllowPublication(std::memory_order order = std::memory_order_release);
  void AcknowledgeAllocationRetirement(std::uint64_t generation);
  void AwaitAllocationRetirement(std::uint64_t generation, std::uint64_t prior_pump);
  void RecordPump();
  [[nodiscard]] std::uint64_t PumpCount() const;
  [[nodiscard]] bool WaitForPumpAfter(std::uint64_t prior);

  template <class Action>
  void AwaitPump(Action&& action) {
    const auto prior = PumpCount();
    std::forward<Action>(action)();
    REQUIRE(WaitForPumpAfter(prior));
  }

  void CheckRetired() const;
  // CLEANUP-IGNORE: This descriptor begins presentation-writer readiness and lifecycle evidence, not fake GPU
  // synchronization and transfer counters.
  mmltk::common::io::ScopedFd readiness;
  // CLEANUP-OFF: These presentation lifecycle facts are independent test evidence with distinct assertions, not
  // a second physical-backend telemetry schema.
  std::atomic<std::uint64_t> timeline{0U};
  std::atomic<std::uint64_t> presentation_revision{0U};
  std::atomic<std::uint64_t> submissions{0U};
  std::atomic<std::uint64_t> browser_terminals{0U};
  std::atomic<std::uint64_t> retirements{0U};
  std::atomic<std::uint64_t> allocation_retirements{0U};
  std::atomic<std::uint64_t> retained_allocation_generation{0U};
  std::atomic<std::uint64_t> retirement_acknowledgement{0U};
  std::atomic<std::uint64_t> constructions{0U};
  std::atomic<std::uint64_t> context_bindings{0U};
  // CLEANUP-ON
  std::atomic_bool allow_publication{true};
  std::atomic_bool fail_pump{false};
  std::atomic_bool retire_binding{false};
  std::atomic_bool source_withdrawal{};
  std::atomic<std::uint64_t> withdrawn_product_revision{};
  std::atomic_bool block_pump{false};
  std::atomic_bool pump_block_reported{false};
  std::atomic<PresentationNativeWriter::Retirement> terminal_retirement{
    PresentationNativeWriter::Retirement::Released};
  std::atomic_uint terminal_custody_notifications{0U};
  std::promise<void> first_submission;
  std::promise<void> second_submission;
  std::promise<void> third_submission;
  std::promise<void> allocation_retired;
  std::promise<void> pump_entered;
  std::promise<void> release_pump;
  std::shared_future<void> pump_release;
  mutable std::mutex pump_mutex;
  std::condition_variable pump_changed;
  std::uint64_t pump_count = 0U;
};

[[nodiscard]] std::unique_ptr<PresentationNativeWriter> make_test_presentation_writer(
    std::shared_ptr<FakeImageBackend>, std::shared_ptr<TestPresentationWriterState>);
[[nodiscard]] PresentationNativeWriterFactory test_presentation_writer_factory(
    std::shared_ptr<FakeImageBackend>, std::shared_ptr<TestPresentationWriterState>);
PresentationShutdownResult shutdown_presentation(PresentationSystem&);

// Declared immediately after the system, before assertions. Event/callback
// storage precedes the system and therefore outlives terminal settlement.
class PresentationScenario final {
public:
  PresentationScenario(PresentationSystem&, std::shared_ptr<TestPresentationWriterState>);
  ~PresentationScenario();
  PresentationScenario(const PresentationScenario&) = delete;
  PresentationScenario& operator=(const PresentationScenario&) = delete;

private:
  PresentationSystem& system_;
  std::shared_ptr<TestPresentationWriterState> state_;
};

inline auto completed_frame_revision(std::uint64_t revision) {
  return [revision](const PresentationSnapshot& state) {
    return state.completed.revision == revision;
  };
}

inline auto completed_frame_source(PresentationSourceIdentity source) {
  return [source](const PresentationSnapshot& state) {
    return state.completed.source == source;
  };
}

template <class Predicate>
PresentationSnapshot present_and_wait(
    PresentationSystem& presentation, const TestPresentationWriterState& writer,
    testsupport::TestNotification& events, PresentationSourceIdentity source, Predicate matches,
    std::source_location caller = std::source_location::current()) {
  static_cast<void>(presentation.Select(source));
  writer.SignalReadiness();
  return await_visual_snapshot(presentation, events, std::move(matches), 2s, {}, caller);
}

PresentationSnapshot select_ready_source(
    PresentationSystem&, const TestPresentationWriterState&, testsupport::TestNotification&,
    PresentationSourceIdentity, std::source_location caller = std::source_location::current());

class TestPresentation final {
public:
  TestPresentation(std::shared_ptr<FakeImageBackend>, std::span<const VisualSourceReader>);
  testsupport::TestNotification events;
  std::shared_ptr<TestPresentationWriterState> writer;
  PresentationSystem system;

private:
  PresentationScenario scenario_;
};

class ProductPresentationSources final {
public:
  ProductPresentationSources();

  [[nodiscard]] std::shared_ptr<FakeImageBackend> backend() const noexcept { return backend_; }

  [[nodiscard]] std::span<const VisualSourceReader> sources() const noexcept { return sources_; }

private:
  std::shared_ptr<FakeImageBackend> backend_;
  std::vector<std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime>> runtimes_;
  std::vector<VisualSourceReader> sources_;
};
}  // namespace mmltk::controller::visual_test_support
