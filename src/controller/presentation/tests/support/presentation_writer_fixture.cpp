#include "presentation_writer_fixture.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>
#include "common/io/event_fd.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_buffer.h"

namespace mmltk::controller::visual_test_support {
TestPresentationWriterState::TestPresentationWriterState()
    : readiness(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)),
      pump_release(release_pump.get_future().share()) {
}

void TestPresentationWriterState::SignalReadiness() const {
  const std::uint64_t value = 1U;
  REQUIRE(::write(readiness.get(), &value, sizeof(value)) == sizeof(value));
}

void TestPresentationWriterState::AllowPublication(std::memory_order order) {
  allow_publication.store(true, order);
  SignalReadiness();
}

void TestPresentationWriterState::AcknowledgeAllocationRetirement(const std::uint64_t generation) {
  retirement_acknowledgement.store(generation, std::memory_order_release);
  SignalReadiness();
}

void TestPresentationWriterState::AwaitAllocationRetirement(const std::uint64_t generation,
                                                            const std::uint64_t prior_pump) {
  AcknowledgeAllocationRetirement(generation);
  REQUIRE(WaitForPumpAfter(prior_pump));
}

void TestPresentationWriterState::RecordPump() {
  {
    std::scoped_lock lock(pump_mutex);
    ++pump_count;
  }
  pump_changed.notify_all();
}

[[nodiscard]] std::uint64_t TestPresentationWriterState::PumpCount() const {
  std::scoped_lock lock(pump_mutex);
  return pump_count;
}

[[nodiscard]] bool TestPresentationWriterState::WaitForPumpAfter(const std::uint64_t prior) {
  std::unique_lock lock(pump_mutex);
  return pump_changed.wait_for(lock, 2s, [&] { return pump_count > prior; });
}

void TestPresentationWriterState::CheckRetired() const {
  CHECK(browser_terminals.load(std::memory_order_acquire) == 1U);
  CHECK(retirements.load(std::memory_order_acquire) == 1U);
}

namespace {
class TestPresentationWriter final : public PresentationNativeWriter {
public:
  TestPresentationWriter(std::shared_ptr<FakeImageBackend> backend,
                         std::shared_ptr<TestPresentationWriterState> state)
      : context_(0, std::move(backend)),
        stream_(context_),
        sample_arena_(context_, mmltk::frameworks::gpu::ImageProductLayout::Clean),
        state_(std::move(state)) {
    state_->constructions.fetch_add(1U, std::memory_order_acq_rel);
  }

  ~TestPresentationWriter() override {
    state_->retirements.fetch_add(1U, std::memory_order_acq_rel);
  }

  void WithdrawDisplay(PresentationSourceIdentity, std::uint64_t through,
                       bool retire_arenas) override {
    state_->withdrawn_product_revision.store(through, std::memory_order_release);
    state_->source_withdrawal.store(true, std::memory_order_release);
    if (retire_arenas)
      state_->retire_binding.store(true, std::memory_order_release);
  }

  void Submit(PresentationSubmittedSource submitted, const VisualSourceReader& reader) override {
    context_.Bind();
    state_->context_bindings.fetch_add(1U, std::memory_order_acq_rel);
    const auto submission = state_->submissions.fetch_add(1U, std::memory_order_acq_rel);
    if (submission == 0U)
      state_->first_submission.set_value();
    if (submission == 1U)
      state_->second_submission.set_value();
    if (submission == 2U)
      state_->third_submission.set_value();
    submitted_ = submitted;
    const auto& frame = submitted.observation.frame;
    const auto width = frame.extent.width;
    const auto height = frame.extent.height;
    if (!Contains(active_, width, height)) {
      if (candidate_ && !Contains(candidate_, width, height))
        candidate_.reset();
      if (!candidate_) {
        candidate_ = Allocation{
          .width = active_ ? std::max(active_->width, width) : width,
          .height = active_ ? std::max(active_->height, height) : height,
          .generation = next_generation_++,
        };
      }
    }
    const auto& target = Contains(active_, width, height) ? *active_ : *candidate_;
    reader_ = std::addressof(reader);
    pending_ = PresentationPublication{
      .capability =
          {
            .surface_high = 1U,
            .surface_low = target.generation,
            .extent = {target.width, target.height},
            .generation = target.generation,
            .condition = PresentationCapabilityCondition::Ready,
          },
    };
  }

  PresentationNativeOutcome Pump(const std::uint64_t current_selection_generation) override {
    context_.Bind();
    state_->context_bindings.fetch_add(1U, std::memory_order_acq_rel);
    const auto consumed = mmltk::common::io::read_counter_fd(state_->readiness.get());
    if (consumed.bytes < 0 && consumed.error != EAGAIN)
      throw std::runtime_error("test presentation readiness read failed");
    if (state_->fail_pump.load(std::memory_order_acquire))
      throw std::runtime_error("test presentation writer failure");
    if (state_->block_pump.load(std::memory_order_acquire)) {
      if (!state_->pump_block_reported.exchange(true, std::memory_order_acq_rel))
        state_->pump_entered.set_value();
      state_->pump_release.wait();
    }
    const auto retirement_acknowledgement =
        state_->retirement_acknowledgement.exchange(0U, std::memory_order_acq_rel);
    if (retiring_ && retirement_acknowledgement == retiring_->generation) {
      retiring_.reset();
      state_->retained_allocation_generation.store(0U, std::memory_order_release);
      const auto prior = state_->allocation_retirements.fetch_add(1U, std::memory_order_acq_rel);
      if (prior == 0U)
        state_->allocation_retired.set_value();
    }
    mmltk::testsupport::ScopedTestCleanup pumped{[state = state_] { state->RecordPump(); }};
    if (state_->retire_binding.exchange(false, std::memory_order_acq_rel)) {
      pending_.reset();
      return {.progress = PresentationNativeProgress::BindingRetired};
    }
    if (submitted_.selection_generation != current_selection_generation) {
      pending_.reset();
      return {
        .progress = PresentationNativeProgress::Superseded,
        .submitted = submitted_,
      };
    }
    if (!pending_ || !state_->allow_publication.load(std::memory_order_acquire)) {
      return {.capability = capability()};
    }
    const bool candidate_target =
        candidate_ && pending_->capability.generation == candidate_->generation;
    if (candidate_target && retiring_)
      return {.capability = capability()};
    auto source = reader_->borrow();
    if (!visual_product_matches_frame(submitted_.observation.frame, source)) {
      pending_.reset();
      reader_ = nullptr;
      return {
        .progress = PresentationNativeProgress::Superseded,
        .submitted = submitted_,
        .capability = capability(),
      };
    }
    // This injected writer includes the simulated browser receiver and its sample storage.
    static_cast<void>(sample_arena_.CopyFrom(stream_, std::move(source)));
    stream_.Synchronize();
    if (candidate_target) {
      if (active_) {
        retiring_ = std::exchange(active_, std::nullopt);
        state_->retained_allocation_generation.store(retiring_->generation,
                                                     std::memory_order_release);
      }
      active_ = std::exchange(candidate_, std::nullopt);
    }
    pending_->timeline_ready = state_->timeline.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    pending_->transfer_sequence = pending_->timeline_ready;
    pending_->presentation_revision =
        state_->presentation_revision.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    auto outcome = PresentationNativeOutcome{
      .progress = PresentationNativeProgress::Published,
      .submitted = submitted_,
      .publication = std::exchange(pending_, std::nullopt).value(),
      .capability = capability(),
    };
    reader_ = nullptr;
    return outcome;
  }

  int poll_fd() const noexcept override { return state_->readiness.get(); }

  PresentationGraphicsIdentity graphics() const noexcept override {
    const auto generation = state_->binding_generation.load(std::memory_order_acquire);
    return generation ? PresentationGraphicsIdentity{1U, 1U, generation}
                      : PresentationGraphicsIdentity{};
  }

  int completion_fd() const noexcept override { return -1; }

  bool wants_write() const noexcept override { return false; }

  void SetExpectedBrowserProcessGroup(pid_t) override {}

  Retirement BrowserPeerLost() noexcept override {
    try {
      context_.Bind();
      state_->context_bindings.fetch_add(1U, std::memory_order_acq_rel);
    } catch (...) {
      return Retirement::ReleasedWithFailure;
    }
    state_->browser_terminals.fetch_add(1U, std::memory_order_acq_rel);
    return state_->terminal_retirement.load(std::memory_order_acquire);
  }

  void TerminalCustodyInstalled() noexcept override {
    state_->terminal_custody_notifications.fetch_add(1U, std::memory_order_acq_rel);
  }

private:
  struct Allocation final {
    std::uint32_t width = 0U;
    std::uint32_t height = 0U;
    std::uint64_t generation = 0U;
  };

  [[nodiscard]] static bool Contains(const std::optional<Allocation>& allocation,
                                     const std::uint32_t width,
                                     const std::uint32_t height) noexcept {
    return allocation && width <= allocation->width && height <= allocation->height;
  }

  [[nodiscard]] PresentationCapability capability() const noexcept {
    const auto* allocation = candidate_ ? std::addressof(*candidate_)
                             : active_  ? std::addressof(*active_)
                                        : nullptr;
    if (allocation == nullptr)
      return {};
    return {
      .surface_high = 1U,
      .surface_low =
          allocation->generation + (state_->advertise_waiting_candidate.load() ? 100U : 0U),
      .extent = {allocation->width, allocation->height},
      .generation =
          allocation->generation + (state_->advertise_waiting_candidate.load() ? 100U : 0U),
      .condition = state_->allow_publication.load(std::memory_order_acquire)
                       ? PresentationCapabilityCondition::Ready
                       : PresentationCapabilityCondition::Admitted,
    };
  }

  mmltk::frameworks::gpu::DeviceContext context_;
  mmltk::frameworks::gpu::ImageStream stream_;
  mmltk::frameworks::gpu::ImageProductBuffer sample_arena_;
  std::shared_ptr<TestPresentationWriterState> state_;
  PresentationSubmittedSource submitted_{};
  const VisualSourceReader* reader_ = nullptr;
  std::optional<PresentationPublication> pending_;
  std::optional<Allocation> active_;
  std::optional<Allocation> candidate_;
  std::optional<Allocation> retiring_;
  std::uint64_t next_generation_ = 1U;
};
}  // namespace

std::unique_ptr<PresentationNativeWriter> make_test_presentation_writer(
    std::shared_ptr<FakeImageBackend> backend, std::shared_ptr<TestPresentationWriterState> state) {
  return std::make_unique<TestPresentationWriter>(std::move(backend), std::move(state));
}

PresentationNativeWriterFactory test_presentation_writer_factory(
    std::shared_ptr<FakeImageBackend> backend, std::shared_ptr<TestPresentationWriterState> state) {
  return [backend = std::move(backend), state = std::move(state)] {
    return make_test_presentation_writer(backend, state);
  };
}

PresentationShutdownResult shutdown_presentation(PresentationSystem& system) {
  system.CloseAdmission();
  system.BrowserPeerLost();
  return system.Shutdown();
}

PresentationScenario::PresentationScenario(PresentationSystem& system,
                                           std::shared_ptr<TestPresentationWriterState> state)
    : system_(system), state_(std::move(state)) {
}

PresentationScenario::~PresentationScenario() {
  mmltk::testsupport::release_test_promise(state_->release_pump);
  if (system_.stopped())
    return;
  static_cast<void>(shutdown_presentation(system_));
}

PresentationSnapshot select_ready_source(PresentationSystem& presentation,
                                         const TestPresentationWriterState& writer,
                                         testsupport::TestNotification& events,
                                         PresentationSourceIdentity source,
                                         std::source_location caller) {
  return present_and_wait(presentation, writer, events, source, completed_frame_source(source),
                          caller);
}

TestPresentation::TestPresentation(std::shared_ptr<FakeImageBackend> backend,
                                   std::span<const VisualSourceReader> sources)
    : writer(std::make_shared<TestPresentationWriterState>()),
      system(kDevice, test_presentation_writer_factory(std::move(backend), writer), sources,
             events.sink()),
      scenario_(system, writer) {
}

ProductPresentationSources::ProductPresentationSources()
    : backend_(std::make_shared<FakeImageBackend>()) {
  constexpr std::array kKinds{
    PresentationSourceKind::Explore, PresentationSourceKind::Annotation,
    PresentationSourceKind::Upscale, PresentationSourceKind::Live,
    PresentationSourceKind::Predict,
  };
  runtimes_.reserve(kKinds.size());
  sources_.reserve(kKinds.size());
  for (std::size_t index = 0U; index != kKinds.size(); ++index) {
    auto runtime = std::make_unique<mmltk::frameworks::gpu::SystemImageRuntime>(
        mmltk::frameworks::gpu::SystemImageRuntimeConfig{.device = 0, .backend = backend_});
    const auto extent = VisualExtent{static_cast<std::uint32_t>(16U + index), 16U};
    runtime->Publish(extent.width, extent.height, [](auto, auto, auto) {});
    auto* const private_runtime = runtime.get();
    const PresentationSourceIdentity identity{kKinds[index], 1U};
    runtimes_.push_back(std::move(runtime));
    sources_.push_back({
      .source = identity,
      .observe =
          [identity, extent] {
            return VisualSourceObservation{
              .frame = visual_frame(identity, extent, 1U),
              .snapshot_revision = 1U,
            };
          },
      .borrow = [private_runtime] { return private_runtime->Borrow(); },
    });
  }
}
}  // namespace mmltk::controller::visual_test_support
