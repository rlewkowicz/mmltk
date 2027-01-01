#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <source_location>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#include "common/types/generation.h"
#include "controller/contracts/diagnostic_context.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/visual/visual_source_reader.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/tests/fake_image_backend.h"

namespace mmltk::controller::visual_test_support {
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using namespace std::chrono_literals;
using mmltk::frameworks::gpu::test_support::Fill;
using mmltk::frameworks::gpu::test_support::FillFakePlanes;

struct MutationCommitProbe final {
  std::promise<void> committed;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
};

template <class System, class Events, class Predicate>
auto await_visual_snapshot(System& system, Events& events, Predicate matches,
                           std::chrono::seconds timeout = 2s,
                           const std::function<bool()>& observed = {},
                           std::source_location caller = std::source_location::current()) {
  decltype(system.snapshot()) value;
  const bool matched = events.Wait(
      [&] {
        if (observed && !observed())
          return false;
        value = system.snapshot();
        return matches(std::as_const(value));
      },
      timeout);
  if (!matched) {
    UNSCOPED_INFO("snapshot wait at " << caller.file_name() << ':' << caller.line());
  }
  REQUIRE(matched);
  return value;
}

class DiagnosticCapture final {
public:
  [[nodiscard]] VisualDiagnosticSink sink() noexcept {
    return {
      .context = this,
      .write =
          [](void* context, const VisualDiagnosticFact fact) noexcept {
            auto& capture = *static_cast<DiagnosticCapture*>(context);
            capture.last_system.store(fact.system, std::memory_order_release);
            if (fact.operation == VisualDiagnosticOperation::StaleThumbnailDiscarded)
              capture.stale_discarded.fetch_add(fact.value, std::memory_order_acq_rel);
            if (fact.operation == VisualDiagnosticOperation::UpscaleResultReused) {
              capture.reused_revision.store(fact.value, std::memory_order_release);
              capture.reused_meaning.store(fact.context.document_meaning_identity,
                                           std::memory_order_release);
              capture.reused_observation.store(fact.context.observation_revision,
                                               std::memory_order_release);
            }
            capture.count.fetch_add(1U, std::memory_order_acq_rel);
          },
    };
  }

  // CLEANUP-OFF: These named trace assertions are independent domain evidence, not physical fake-backend
  // allocation and transfer counters.
  std::atomic<std::uint64_t> count{0U};
  std::atomic<std::uint64_t> stale_discarded{0U};
  std::atomic<std::uint64_t> reused_revision{0U};
  std::atomic<std::uint64_t> reused_meaning{0U};
  std::atomic<std::uint64_t> reused_observation{0U};
  std::atomic<contracts::DiagnosticOwner> last_system{contracts::DiagnosticOwner::Explore};
  // CLEANUP-ON
};

constexpr VisualDeviceSettings kDevice{
  .device = 0,
  .maximum_width = 1024U,
  .maximum_height = 1024U,
};
[[nodiscard]] bool has_cuda_device();
[[nodiscard]] VisualDocumentRead test_document(
    mmltk::frameworks::gpu::BorrowedImageProductReadView pixels);

template <class System>
[[nodiscard]] VisualSourceReader read_from(System& system) {
  return {
    .source = system.snapshot().frame.source,
    .observe =
        [&system] {
          const auto snapshot = system.snapshot();
          return VisualSourceObservation{.frame = snapshot.frame,
                                         .snapshot_revision = snapshot.revision};
        },
    .borrow = [&system] { return system.BorrowFrame(); },
  };
}

class MutableVisualSource final {
public:
  MutableVisualSource(std::shared_ptr<FakeImageBackend> backend, const VisualExtent extent,
                      const std::uint8_t value = 1U)
      : runtime_(mmltk::frameworks::gpu::SystemImageRuntimeConfig{
          .device = 0,
          .backend = std::move(backend),
          .output_layout = mmltk::frameworks::gpu::ImageProductLayout::CleanAndSemantic}) {
    Publish(extent, value);
  }

  void Publish(const VisualExtent extent, const std::uint8_t value) {
    runtime_.Publish(
        extent.width, extent.height,
        FillFakePlanes{.clean = value, .semantic = static_cast<std::uint8_t>(value + 20U)});
    const auto borrowed = runtime_.Borrow();
    REQUIRE(borrowed.valid());
    std::scoped_lock lock(mutex_);
    frame_ = visual_frame(identity_, extent, borrowed.plane(0U).revision());
    frame_.clean_revision = frame_.revision;
    snapshot_revision_ = mmltk::common::types::advance_monotonic_identity(snapshot_revision_);
  }

  void SetSemantics(const std::uint8_t value) {
    const auto current = frame();
    auto candidate = runtime_.AcquireOutput({}, runtime_.Completed());
    runtime_.Publish(candidate, current.extent.width, current.extent.height,
                     FillFakePlanes{.semantic = value});
    static_cast<void>(runtime_.CommitOutput(std::move(candidate)));
    std::scoped_lock lock(mutex_);
    frame_.revision = runtime_.OutputFacts().revision;
    snapshot_revision_ = mmltk::common::types::advance_monotonic_identity(snapshot_revision_);
  }

  [[nodiscard]] mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate TryReserveOutput() {
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline;
    return runtime_.TryAcquireOutput(baseline);
  }

  [[nodiscard]] VisualFrame frame() const {
    std::scoped_lock lock(mutex_);
    return frame_;
  }

  [[nodiscard]] VisualDocumentRead BorrowExact(const VisualFrame& frame) const {
    if (frame.source != identity_)
      return {};
    return test_document(borrow_matching_visual_product(frame, runtime_.Borrow()));
  }

  [[nodiscard]] ExactVisualDocumentBorrower WithDocument(
      std::shared_ptr<const VisualDocument> document) {
    return [this, document = std::move(document)](const VisualFrame& frame) {
      auto read = BorrowExact(frame);
      read.document = document;
      return read;
    };
  }

  [[nodiscard]] VisualSourceReader reader() {
    return {
      .source = identity_,
      .observe =
          [this] {
            std::scoped_lock lock(mutex_);
            return VisualSourceObservation{.frame = frame_,
                                           .snapshot_revision = snapshot_revision_};
          },
      .borrow = [this] { return runtime_.Borrow(); },
    };
  }

private:
  mutable std::mutex mutex_;
  mmltk::frameworks::gpu::SystemImageRuntime runtime_;
  PresentationSourceIdentity identity_{PresentationSourceKind::Explore, 1U};
  VisualFrame frame_{};
  std::uint64_t snapshot_revision_ = 0U;
};
}  // namespace mmltk::controller::visual_test_support
