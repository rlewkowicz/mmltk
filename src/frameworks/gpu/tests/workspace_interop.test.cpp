#include "dma_test_fixture.h"
#include "device_execution_fixture.h"
#include "frameworks/gpu/image/image_product_pool.h"
#include "frameworks/gpu/image/image_pixel_history.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "vulkan_workspace_fixture.h"
#include "test_support/async/async_test_utils.hpp"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/image/image_workspace_access.h"
#include "frameworks/gpu/image/imported_image_buffer.h"
#include "frameworks/gpu/image/external_graphics_timeline.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include "test_support/async/async_test_assertions.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cuda.h>
#include <exception>
#include <source_location>
#include <fcntl.h>
#include <future>
#include <memory>
#include <optional>
#include <limits>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <sys/mman.h>
#include <vector>
#include "fake_image_backend.h"
#include "frameworks/gpu/memory/detail/nccl_publication.h"

namespace mmltk::frameworks::gpu {
namespace {
namespace test = mmltk::testsupport;
using test_support::ImageWorkspaceTestAccess;
constexpr char tags[] = "[gpu][workspace]";
using std::chrono_literals::operator""s;
using std::chrono_literals::operator""ms;
using test_support::FakeImageBackend;
using test_support::FillFakePlanes;
using test_support::make_clean_semantic_runtime;
using test_support::RuntimeFactory;

TEST_CASE(
    "Display context rebinding shares same-device custody and cleans partial event construction",
    tags) {
  auto backend = std::make_shared<FakeImageBackend>();
  {
    DeviceContext producer(0, backend);
    auto same = producer.OnDevice(0);
    CHECK(backend->contexts_created == 1U);
    auto display = producer.OnDevice(1);
    CHECK(backend->contexts_created == 2U);
    backend->FailAfter(FakeImageBackend::FailurePoint::CreateEvent);
    CHECK_THROWS(display.CreateEvent());
    CHECK(backend->events_created == 0U);
    const auto event = display.CreateEvent();
    ImageStream stream(display);
    stream.Record(event);
    stream.AwaitEvent(event);
    stream.Synchronize();
    display.DestroyEvent(event);
    CHECK(backend->events_destroyed == 1U);
  }
  CHECK(backend->contexts_destroyed == 2U);
  CHECK(backend->streams_destroyed == 1U);
}

TEST_CASE("Display import failure retains independent backing and reports cleanup failure", tags) {
  using test_support::ImportedImageBufferTestAccess;
  // CLEANUP-IGNORE: The shared fake-backend reset factory precedes independent runtime construction-failure lifetimes.
  auto backend = test_support::ResetImageBackend();
  SystemImageRuntime runtime({.device = 0, .backend = backend});
  const auto initiating =
      std::make_exception_ptr(std::invalid_argument("rejected workspace initialization"));
  ImageWorkspaceTestAccess::initialize_failure = initiating;
  ImportedImageBufferTestAccess::unmap_result = CUDA_ERROR_UNKNOWN;
  auto workspace = ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout());
  std::exception_ptr failure;
  try {
    workspace->Admit(workspace->identity(), workspace->layout().device_incarnation);
  } catch (...) {
    failure = std::current_exception();
  }
  REQUIRE(failure);
  CHECK(test_support::ContainsImageFailure(failure, initiating));
  CHECK(is_image_execution_failure(failure));
  CHECK(workspace->retired());
  CHECK_THROWS(workspace->Admit(workspace->identity(), workspace->layout().device_incarnation));
  workspace.reset();
  CHECK(ImportedImageBufferTestAccess::unmaps == 1U);
  CHECK(backend->contexts_destroyed == 0U);
  CHECK(runtime.Retire().safe_to_destroy);
  ImageWorkspaceTestAccess::Reset();
}

TEST_CASE("Partial display stream construction retains its context and both failures", tags) {
  // CLEANUP-IGNORE: The shared fake-backend reset factory precedes independent runtime construction-failure lifetimes.
  auto backend = test_support::ResetImageBackend();
  SystemImageRuntime runtime({.device = 0, .backend = backend});
  const auto initiating =
      std::make_exception_ptr(std::runtime_error("display stream creation failed"));
  const auto cleanup =
      std::make_exception_ptr(std::runtime_error("display context unavailable during cleanup"));
  backend->FailAfter(FakeImageBackend::FailurePoint::CreateStream, 0U, initiating);
  backend->FailDeviceBinding(1, cleanup);
  std::exception_ptr failure;
  try {
    static_cast<void>(
        ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout()));
  } catch (...) {
    failure = std::current_exception();
  }
  CHECK(test_support::ContainsImageFailure(failure, initiating));
  CHECK(test_support::ContainsImageFailure(failure, cleanup));
  CHECK(backend->contexts_created == 2U);
  CHECK(backend->contexts_destroyed == 0U);
  CHECK(ImageWorkspaceTestAccess::initialized == 0U);
  runtime.BindContext();
  CHECK(runtime.Retire().safe_to_destroy);
}

// CLEANUP-IGNORE: Admission rejection and partial display construction need different failure injection and cleanup expectations.
TEST_CASE("Safe workspace rejection releases candidates and permits a fresh admission", tags) {
  auto backend = test_support::ResetImageBackend();
  SystemImageRuntime runtime({.device = 0, .backend = backend});
  auto layout = ImageWorkspaceTestAccess::Layout();
  layout.pitch_bytes = 1U;
  CHECK_THROWS_AS(test_support::ImageWorkspaceTestAccess::Create(backend, layout),
                  std::invalid_argument);
  CHECK(backend->contexts_created == 2U);
  ImageWorkspaceTestAccess::initialize_failure =
      std::make_exception_ptr(std::invalid_argument("rejected UUID"));
  {
    auto rejected =
        test_support::ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout());
    CHECK_THROWS_AS(rejected->Admit(rejected->identity(), rejected->layout().device_incarnation),
                    std::invalid_argument);
  }
  CHECK(backend->contexts_destroyed == 2U);
  CHECK(backend->streams_destroyed == 1U);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 1U);
  ImageWorkspaceTestAccess::initialize_failure = {};
  auto workspace =
      test_support::ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout());
  CHECK_THROWS_AS(workspace->Admit(workspace->identity(), 99U), std::invalid_argument);
  workspace->Admit(workspace->identity(), workspace->layout().device_incarnation);
  workspace.reset();
  auto retry =
      test_support::ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout());
  mmltk::common::io::ScopedFd queued(::memfd_create("pending-backing", MFD_CLOEXEC));
  const int descriptor = queued.get();
  REQUIRE(descriptor >= 0);
  REQUIRE(retry->QueueAllocation(std::move(queued)));
  CHECK_FALSE(retry->WriteAvailable());
  CHECK_FALSE(retry->ReserveWrite());
  CHECK(retry->StorageFootprint().device_bytes == 0U);
  retry->Withdraw();
  CHECK(::fcntl(descriptor, F_GETFD) == -1);
  CHECK(errno == EBADF);
  retry.reset();
  CHECK(runtime.Retire().safe_to_destroy);
}

TEST_CASE("Workspace admission settles an unsuccessful capacity clear before releasing its import",
          "[gpu][workspace][copy]") {
  const auto boundary = GENERATE(FakeImageBackend::FailurePoint::Clear,
                                 FakeImageBackend::FailurePoint::SynchronizeStream);
  const auto backend = test_support::ResetImageBackend();
  auto rejected = ImageWorkspaceTestAccess::Create(backend, ImageWorkspaceTestAccess::Layout(0));
  backend->FailAfter(boundary);
  CHECK_THROWS(rejected->Admit(rejected->identity(), rejected->layout().device_incarnation));
  CHECK_FALSE(rejected->admitted());
  CHECK_FALSE(rejected->ReserveWrite());
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 1U);
  auto replacement =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout(0));
  CHECK(replacement->admitted());
  CHECK(replacement->identity() != rejected->identity());
}

struct PublishedWorkspaceImage final {
  std::shared_ptr<FakeImageBackend> backend = test_support::ResetImageBackend();
  SystemImageRuntime runtime{test_support::WorkspaceRuntimeConfig(backend)};

  PublishedWorkspaceImage() { runtime.Publish(4U, 3U, FillFakePlanes{.clean = 37}); }
};

struct WorkspaceRuntimeFixture final {
  std::shared_ptr<FakeImageBackend> backend = std::make_shared<FakeImageBackend>();
  DeviceContext display{0, backend};
  SystemImageRuntime runtime{test_support::WorkspaceRuntimeConfig(backend)};

  WorkspaceRuntimeFixture() { test_support::ImageWorkspaceTestAccess::Reset(); }

  auto PublishWorkspace(const int device) {
    auto workspace = ImageWorkspaceTestAccess::CreateAdmitted(
        display.OnDevice(device), ImageWorkspaceTestAccess::Layout(device));
    runtime.Publish(4U, 3U, FillFakePlanes{.clean = 37});
    REQUIRE(runtime.PrepareDisplay(runtime.Completed().revision(), workspace));
    // The next clean publication exercises the production direct-alias path.
    runtime.Publish(4U, 3U, FillFakePlanes{.clean = 37});
    return std::pair{std::move(workspace), runtime.Completed()};
  }
};

class WorkspaceAccessPeer final {
public:
  explicit WorkspaceAccessPeer(std::shared_ptr<ImageWorkspace> workspace)
      : workspace_(std::move(workspace)) {
    auto descriptor = workspace_->ExportAccessDescriptor();
    void* mapping = ::mmap(nullptr, sizeof(ImageWorkspaceAccessSignal), PROT_READ | PROT_WRITE,
                           MAP_SHARED, descriptor.get(), 0);
    if (mapping == MAP_FAILED)
      throw std::runtime_error("test workspace access mapping failed");
    signal_ = static_cast<ImageWorkspaceAccessSignal*>(mapping);
  }

  ~WorkspaceAccessPeer() {
    Release();
    ::munmap(signal_, sizeof(ImageWorkspaceAccessSignal));
  }

  std::uint64_t Access() const {
    return std::atomic_ref{signal_->access}.load(std::memory_order_acquire);
  }

  auto Padding() const {
    REQUIRE((Access() & kWorkspaceAccessMask) == kWorkspaceAccessReading);
    return std::tuple{signal_->padding_generation, signal_->bounded_width, signal_->bounded_height};
  }

  bool Acquire(std::uint64_t access, std::uint64_t generation) {
    if ((access & kWorkspaceAccessMask) != kWorkspaceAccessAvailable ||
        (access & kWorkspaceAccessRevoked) != 0U ||
        std::atomic_ref{signal_->generation}.load(std::memory_order_relaxed) != generation)
      return false;
    return std::atomic_ref{signal_->access}.compare_exchange_strong(
        access, (access & ~kWorkspaceAccessMask) | kWorkspaceAccessReading,
        std::memory_order_acq_rel);
  }

  void Release() {
    const auto generation = std::atomic_ref{signal_->generation}.load(std::memory_order_acquire);
    if (workspace_->Acquired(generation))
      workspace_->CompleteRead(generation, 0);
  }

  void Abandon() {
    auto access = std::atomic_ref{signal_->access};
    auto expected = access.load(std::memory_order_acquire);
    do {
      const auto role = (expected & kWorkspaceAccessRevoked) != 0U ? kWorkspaceAccessEmpty
                                                                   : kWorkspaceAccessAvailable;
      if (access.compare_exchange_weak(expected, (expected & ~kWorkspaceAccessMask) | role,
                                       std::memory_order_acq_rel))
        return;
    } while (true);
  }

  void TerminalComplete(std::uint64_t reading) {
    const auto revoked = reading | kWorkspaceAccessRevoked;
    auto expected = reading;
    if (std::atomic_ref{signal_->access}.compare_exchange_strong(expected, revoked,
                                                                 std::memory_order_acq_rel) ||
        expected == revoked)
      std::atomic_ref{signal_->terminal_read_complete}.store(revoked, std::memory_order_release);
  }

  void StaleTerminalReceipt(std::uint64_t receipt) {
    std::atomic_ref{signal_->terminal_read_complete}.store(receipt, std::memory_order_release);
  }

private:
  std::shared_ptr<ImageWorkspace> workspace_;
  ImageWorkspaceAccessSignal* signal_ = nullptr;
};

TEST_CASE(
    "Acquired display padding follows every physical write including unoffered and failed "
    "finalizations",
    "[gpu][workspace][copy]") {
  auto backend = test_support::ResetImageBackend();
  SystemImageRuntime product(
      {.device = 0, .backend = backend, .output_layout = ImageProductLayout::CleanAndSemantic});
  auto workspace =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout(0));
  CHECK(backend->plane_clears == 1U);
  WorkspaceAccessPeer peer{workspace};
  const auto capacity = workspace->plane(4U, 3U);
  const auto pixel = [&](unsigned x, unsigned y) {
    return *(reinterpret_cast<const std::uint8_t*>(capacity.data) +
             y * capacity.descriptor.pitch_bytes + 4U * x);
  };
  CHECK(pixel(3, 2) == 0);
  const auto write = [&](unsigned w, unsigned h, std::uint8_t color, bool bounded = true,
                         bool fail = false) {
    product.Publish(w, h, [](auto, auto, auto) {});
    workspace->Finalize(product.Borrow(), {}, [&](auto, auto, auto dst, auto& coverage, auto) {
      for (unsigned y = 0; y < dst.descriptor.height; ++y)
        std::memset(reinterpret_cast<std::byte*>(dst.data) + y * dst.descriptor.pitch_bytes, color,
                    bounded ? dst.descriptor.row_bytes() : dst.descriptor.pitch_bytes);
      coverage.writes_within_extent = bounded;
      if (fail)
        throw std::runtime_error("failed after pixel write");
    });
  };
  const auto observe = [&](unsigned w, unsigned h) {
    REQUIRE(peer.Acquire(peer.Access(), workspace->revision()));
    const auto [generation, width, height] = peer.Padding();
    CHECK(width == w);
    CHECK(height == h);
    peer.Release();
    return generation;
  };
  write(4, 3, 10);
  const auto full = observe(4, 3);
  write(1, 1, 20);
  const auto small = observe(1, 1);
  REQUIRE(small > full);
  CHECK(pixel(0, 0) == 20);
  CHECK(pixel(1, 0) == 10);
  CHECK(pixel(3, 2) == 10);
  write(1, 1, 30);
  CHECK(observe(1, 1) == small);
  write(3, 2, 40);  // Native completed this write without offering it.
  write(1, 1, 50);
  const auto after_growth = observe(1, 1);
  CHECK(after_growth > small);
  CHECK(pixel(2, 1) == 40);
  CHECK(pixel(3, 2) == 10);
  CHECK_THROWS(write(4, 3, 60, true, true));
  write(1, 1, 70);
  CHECK(observe(1, 1) > after_growth);
  CHECK(pixel(3, 2) == 60);
  write(1, 1, 80, false);
  CHECK(observe(0, 0) == 0);
  CHECK(pixel(3, 0) == 80);
  write(2, 2, 90);
  CHECK(observe(2, 2) > after_growth);
  CHECK(pixel(3, 0) == 80);
  CHECK(pixel(1, 1) == 90);
}

TEST_CASE("Shared display custody detaches raw aliases and never overwrites an unread offer",
          "[gpu][workspace][display]") {
  WorkspaceRuntimeFixture fixture;
  auto [workspace, product] = fixture.PublishWorkspace(0);
  const auto offered_revision = workspace->revision();
  const auto offered_plane = product.Borrow().plane(0U).plane().data;
  REQUIRE(workspace->ReserveDisplayWrite());
  workspace->CancelWrite();  // Publish the offer while retaining graphics ownership.
  CHECK_FALSE(workspace->ReserveWrite());
  CHECK_FALSE(workspace->ReserveDisplayWrite());
  WorkspaceAccessPeer peer(workspace);
  const auto publish_next = [&] {
    auto candidate = fixture.runtime.TryAcquireOutput(product);
    REQUIRE(candidate.valid());
    fixture.runtime.Publish(candidate, 4U, 3U, [](auto, auto, auto) {});
    product = fixture.runtime.CommitOutput(std::move(candidate));
  };
  publish_next();
  CHECK(product.Borrow().plane(0U).plane().data != offered_plane);
  CHECK(workspace->revision() == offered_revision);
  CHECK(workspace->product_owner() == 0U);
  REQUIRE(peer.Acquire(peer.Access(), offered_revision));
  CHECK(std::get<0>(peer.Padding()) == 0U);
  CHECK_FALSE(workspace->ReserveWrite());
  peer.Release();
  REQUIRE(workspace->ReserveDisplayWrite());
  REQUIRE(fixture.runtime.PrepareDisplay(product.revision(), workspace));
  workspace->CancelWrite();
  REQUIRE(peer.Acquire(peer.Access(), product.revision()));
  peer.Release();
  const auto copies = fixture.backend->same_copies.load();
  publish_next();
  CHECK(product.Borrow().plane(0U).plane().data == offered_plane);
  // A first reattachment may preserve a private baseline. Subsequent clean
  // production writes directly into the admitted final allocation.
  CHECK(fixture.backend->same_copies.load() <= copies + 1U);
  const auto direct_copies = fixture.backend->same_copies.load();
  publish_next();
  CHECK(fixture.backend->same_copies.load() == direct_copies);
  product = {};
}

TEST_CASE("Two completed display offers settle independently without mailbox custody",
          "[gpu][workspace][display]") {
  WorkspaceRuntimeFixture fixture;
  auto [older, older_product] = fixture.PublishWorkspace(0);
  WorkspaceRuntimeFixture other;
  auto [newer, newer_product] = other.PublishWorkspace(0);
  REQUIRE(older->ReserveDisplayWrite());
  REQUIRE(newer->ReserveDisplayWrite());
  older->CancelWrite();
  newer->CancelWrite();
  WorkspaceAccessPeer old_peer(older), new_peer(newer);
  REQUIRE(new_peer.Acquire(new_peer.Access(), newer_product.revision()));
  REQUIRE(old_peer.Acquire(old_peer.Access(), older_product.revision()));
  // A failed release-only submission returns its acquisition reservation;
  // it does not return native display ownership or overwrite the offer.
  old_peer.Abandon();
  CHECK_FALSE(older->ReserveDisplayWrite());
  REQUIRE(old_peer.Acquire(old_peer.Access(), older_product.revision()));
  CHECK_FALSE(older->WriteAvailable());
  CHECK_FALSE(newer->WriteAvailable());
  const auto copies = fixture.backend->same_copies.load();
  old_peer.Release();  // Actual release-only completion, without a mailbox.
  CHECK(older->WriteAvailable());
  CHECK_FALSE(newer->WriteAvailable());
  REQUIRE(older->ReserveDisplayWrite());
  older->CancelDisplayWrite();
  new_peer.Release();  // The newer image's independent last-reader completion.
  CHECK(newer->WriteAvailable());
  REQUIRE(newer->ReserveDisplayWrite());
  newer->CancelDisplayWrite();
  CHECK(fixture.backend->same_copies.load() == copies);
  CHECK(older_product.revision() == older->revision());
  CHECK(newer_product.revision() == newer->revision());
}

TEST_CASE("A submitted display read survives terminal loss until exact completion",
          "[gpu][workspace][display]") {
  WorkspaceRuntimeFixture fixture;
  auto [workspace, product] = fixture.PublishWorkspace(0);
  REQUIRE(workspace->ReserveDisplayWrite());
  workspace->CancelWrite();
  WorkspaceAccessPeer peer(workspace);
  REQUIRE(peer.Acquire(peer.Access(), product.revision()));
  const auto reading = peer.Access();
  workspace->Withdraw();
  CHECK_FALSE(workspace->TerminalReadComplete(product.revision()));
  CHECK_FALSE(workspace->ReserveDisplayWrite());
  peer.TerminalComplete(reading);
  REQUIRE(workspace->TerminalReadComplete(product.revision()));
  workspace->CompleteRead(product.revision(), 0);
  CHECK_FALSE(workspace->Acquired(product.revision()));
}

TEST_CASE(
    "Display producer detachment waits for actual raw readers and preserves retained products",
    "[gpu][workspace][display]") {
  WorkspaceRuntimeFixture fixture;
  auto [workspace, product] = fixture.PublishWorkspace(0);
  const auto revision = product.revision();
  auto raw = product.Borrow();
  REQUIRE(workspace->ReserveDisplayWrite());
  const auto allocation = raw.plane(0U).plane().data;
  CHECK_FALSE(fixture.runtime.DetachDisplay(workspace));
  raw = {};
  REQUIRE(fixture.runtime.DetachDisplay(workspace));
  CHECK(workspace->product_owner() == 0U);
  CHECK(product.revision() == revision);
  CHECK(product.Borrow().plane(0U).plane().data != allocation);
  workspace->CancelDisplayWrite();
  product = {};
}

TEST_CASE("Exact external acquisition races replacement without reusing a held fallback",
          "[gpu][workspace][acquisition]") {
  auto backend = test_support::ResetImageBackend();
  auto config = test_support::WorkspaceRuntimeConfig(backend);
  config.output_buffer_count = 2U;
  SystemImageRuntime runtime(std::move(config));
  const auto workspace = [&] {
    auto result = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
        backend, test_support::ImageWorkspaceTestAccess::Layout(0));
    return result;
  };
  auto current = workspace();
  auto overflow = workspace();
  WorkspaceAccessPeer current_peer(current);
  WorkspaceAccessPeer overflow_peer(overflow);
  auto candidate = runtime.AcquireOutput();
  runtime.Publish(candidate, 4U, 3U, FillFakePlanes{.clean = 11U});
  auto baseline = runtime.CommitOutput(std::move(candidate));
  REQUIRE(runtime.PrepareDisplay(baseline.revision(), current));
  const auto held_revision = current->revision();
  auto current_read = baseline.BorrowWorkspace();
  REQUIRE(current_read.valid());
  const auto current_pointer = current_read.plane().data;
  current_read = {};
  REQUIRE(current_peer.Acquire(current_peer.Access(), held_revision));
  CHECK_FALSE(current->ReserveWrite());
  candidate = runtime.TryAcquireOutput(baseline);
  REQUIRE(candidate.valid());
  runtime.Publish(candidate, 4U, 3U, FillFakePlanes{.clean = 22U});
  baseline = runtime.CommitOutput(std::move(candidate));
  REQUIRE(runtime.PrepareDisplay(baseline.revision(), overflow));
  const auto old_access = overflow_peer.Access();
  const auto old_revision = overflow->revision();
  const auto copies = backend->same_copies.load();
  REQUIRE(overflow->ReserveDisplayWrite());
  overflow->InvalidateWrite();
  candidate = runtime.TryAcquireOutput(baseline);
  REQUIRE(candidate.valid());
  CHECK_FALSE(overflow_peer.Acquire(old_access, old_revision));
  runtime.PublishRetained(candidate, 4U, 3U, FillFakePlanes{.clean = 33U});
  baseline = runtime.CommitOutput(std::move(candidate));
  REQUIRE(runtime.PrepareDisplay(baseline.revision(), overflow));
  overflow->CancelDisplayWrite();
  CHECK(backend->same_copies == copies);
  CHECK_FALSE(overflow_peer.Acquire(old_access, old_revision));
  CHECK(current->revision() == held_revision);
  CHECK(*reinterpret_cast<const std::uint8_t*>(current_pointer) == 11U);
  REQUIRE(overflow_peer.Acquire(overflow_peer.Access(), overflow->revision()));
  auto raw_progress = runtime.TryAcquireOutput(baseline);
  REQUIRE(raw_progress.valid());
  raw_progress = {};
  CHECK_FALSE(overflow->ReserveWrite());
  current_peer.Release();
  candidate = runtime.TryAcquireOutput(baseline);
  REQUIRE(candidate.valid());
  candidate = {};
  overflow_peer.Release();
  // Canceling an untouched offer still advances admission's epoch: a stale
  // reader cannot win an ABA even when the physical pixel generation repeats.
  const auto prior = overflow_peer.Access();
  REQUIRE(overflow->ReserveWrite());
  overflow->CancelWrite();
  CHECK_FALSE(overflow_peer.Acquire(prior, overflow->revision()));
  CHECK(overflow_peer.Acquire(overflow_peer.Access(), overflow->revision()));
  // Withdrawal and acquisition share the same gate in either order. An
  // acquired reader settles normally; an unacquired offer cannot be acquired
  // after the native receiver has begun retiring its timeline and memory.
  const auto current_offer = current_peer.Access();
  current->Withdraw();
  CHECK_FALSE(current_peer.Acquire(current_offer, current->revision()));
  CHECK(current->WriteAvailable());
  REQUIRE(current->ReserveWrite());
  current->CancelWrite();
  CHECK_FALSE(current_peer.Acquire(current_peer.Access(), current->revision()));
  overflow->Withdraw();
  CHECK(overflow->Acquired(overflow->revision()));
  SECTION("Submitted read settles positively") {
    overflow_peer.Release();
  }
  SECTION("Failed submission abandons without reopening withdrawn acquisition") {
    overflow_peer.Abandon();
  }
  CHECK_FALSE(overflow->Acquired(overflow->revision()));
  CHECK_FALSE(overflow_peer.Acquire(overflow_peer.Access(), overflow->revision()));
  REQUIRE(overflow->ReserveWrite());
  overflow->CancelWrite();
  CHECK_FALSE(overflow_peer.Acquire(overflow_peer.Access(), overflow->revision()));
}

TEST_CASE("Workspace withdrawal linearizes against an external thread holding an observed offer",
          "[gpu][workspace][acquisition]") {
  for (const bool withdrawal_first : {false, true}) {
    CAPTURE(withdrawal_first);
    WorkspaceRuntimeFixture fixture;
    auto [workspace, baseline] = fixture.PublishWorkspace(1);
    WorkspaceAccessPeer peer(workspace);
    const auto offer = peer.Access();
    const auto revision = workspace->revision();
    std::barrier boundary{2};
    bool acquired = false;
    std::jthread browser([&] {
      if (!withdrawal_first)
        acquired = peer.Acquire(offer, revision);
      boundary.arrive_and_wait();
      if (withdrawal_first)
        acquired = peer.Acquire(offer, revision);
      boundary.arrive_and_wait();
    });
    if (withdrawal_first)
      workspace->Withdraw();
    boundary.arrive_and_wait();
    if (!withdrawal_first)
      workspace->Withdraw();
    boundary.arrive_and_wait();
    browser.join();
    CHECK(workspace->retired());
    CHECK(acquired == !withdrawal_first);
    CHECK(workspace->Acquired(revision) == acquired);
    CHECK((peer.Access() & kWorkspaceAccessRevoked) != 0U);
    CHECK_FALSE(peer.Acquire(offer, revision));
    if (acquired) {
      CHECK_FALSE(workspace->ReserveWrite());
      workspace->CompleteRead(revision, 0);
      CHECK_THROWS(workspace->CompleteRead(revision, 0));
    }
    REQUIRE(workspace->ReserveWrite());
    workspace->CancelWrite();
    CHECK_FALSE(peer.Acquire(peer.Access(), revision));
  }
}

TEST_CASE(
    "Lost acquisition notification requires the exact terminal completion receipt before source "
    "reuse",
    "[gpu][workspace][acquisition]") {
  WorkspaceRuntimeFixture fixture;
  auto [workspace, baseline] = fixture.PublishWorkspace(1);
  WorkspaceAccessPeer peer(workspace);
  const auto revision = workspace->revision();
  REQUIRE(peer.Acquire(peer.Access(), revision));
  const auto previous_read = peer.Access();
  peer.Release();
  // A canceled write changes physical admission even if no pixels changed.
  REQUIRE(workspace->ReserveWrite());
  workspace->CancelWrite();
  CHECK(workspace->revision() == revision);
  peer.StaleTerminalReceipt(previous_read | kWorkspaceAccessRevoked);
  std::barrier submitted{2};
  std::barrier finish_gpu{2};
  std::barrier completed{2};
  bool acquired = false;
  std::jthread browser([&] {
    acquired = peer.Acquire(peer.Access(), revision);
    const auto read = peer.Access();
    submitted.arrive_and_wait();
    finish_gpu.arrive_and_wait();
    // The peer publishes this only at the physical GPU owner's completion
    // boundary. The host receives no Acquired socket record in this case.
    if (acquired)
      peer.TerminalComplete(read);
    completed.arrive_and_wait();
  });
  submitted.arrive_and_wait();
  CHECK(acquired);
  workspace->Withdraw();
  CHECK(workspace->Acquired(revision));
  CHECK_FALSE(workspace->TerminalReadComplete(revision));
  CHECK_FALSE(workspace->ReserveWrite());
  finish_gpu.arrive_and_wait();
  completed.arrive_and_wait();
  browser.join();
  REQUIRE(workspace->TerminalReadComplete(revision));
  CHECK_FALSE(workspace->TerminalReadComplete(revision + 1U));
  CHECK_FALSE(peer.Acquire(peer.Access(), revision));
  workspace->CompleteRead(revision, 0);
  CHECK_FALSE(workspace->TerminalReadComplete(revision));
  CHECK_THROWS(workspace->CompleteRead(revision, 0));
  const auto old_receipt = (peer.Access() & ~kWorkspaceAccessMask) | kWorkspaceAccessReading;
  REQUIRE(workspace->ReserveWrite());
  workspace->CancelWrite();
  peer.StaleTerminalReceipt(old_receipt);
  CHECK_FALSE(workspace->TerminalReadComplete(revision));
  CHECK_FALSE(peer.Acquire(peer.Access(), revision));
}

TEST_CASE(
    "Completed producer alias failure clears the old mapping and permits a fresh context retry",
    tags) {
  auto backend = test_support::ResetImageBackend();
  const auto finalize = [](auto clean, auto, auto destination, auto, auto) {
    test_support::CopyImagePlane(destination, clean);
  };
  auto first = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend, .workspace_finalize = finalize});
  auto second = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend, .workspace_finalize = finalize});
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout(0));
  first->Publish(4U, 3U, FillFakePlanes{.clean = 17});
  REQUIRE(first->PrepareDisplay(first->Completed().revision(), workspace));
  const auto failure =
      std::make_exception_ptr(std::runtime_error("completed prior alias execution"));
  // Workspace settlement visits the display stream, then its distinct
  // producer-context alias stream.
  backend->FailAfter(FakeImageBackend::FailurePoint::SynchronizeStream, 1U, failure);
  const auto prior = workspace->Settle();
  REQUIRE(prior.completion_reached);
  CHECK(test_support::ContainsImageFailure(prior.failure, failure));
  REQUIRE(first->DetachDisplay(workspace));
  REQUIRE(first->Retire().safe_to_destroy);
  first.reset();
  second->Publish(4U, 3U, FillFakePlanes{.clean = 63});
  const auto observed = second->ObserveWorkspace();
  std::exception_ptr rotated;
  try {
    static_cast<void>(second->PrepareDisplay(observed.product_revision, workspace));
  } catch (...) {
    rotated = std::current_exception();
  }
  CHECK(test_support::ContainsImageFailure(rotated, failure));
  CHECK_FALSE(workspace->retired());
  CHECK_FALSE(workspace->Contains({observed.product_owner, observed.product_revision}));
  CHECK(workspace->revision() == 0U);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 1U);
  REQUIRE(second->PrepareDisplay(observed.product_revision, workspace));
  CHECK(workspace->Contains({observed.product_owner, observed.product_revision}));
  CHECK(*reinterpret_cast<const std::byte*>(workspace->plane(4U, 3U).data) == std::byte{63});
  REQUIRE(second->DetachDisplay(workspace));
  const auto retired = second->Retire();
  CHECK(retired.safe_to_destroy);
  CHECK_FALSE(retired.failure);
  CHECK_FALSE(retired.custody.valid());
  second.reset();
  const auto observation = workspace->ObserveRetirement();
  workspace.reset();
  const auto released = observation.TakeResult();
  CHECK(released.complete);
  CHECK(released.settlement.completion_reached);
  CHECK_FALSE(released.settlement.failure);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 3U);
  CHECK(test_support::ImportedImageBufferTestAccess::allocation_releases == 3U);
  CHECK(backend->streams_destroyed == 5U);
  CHECK(backend->events_created == backend->events_destroyed);
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
}

TEST_CASE("Producer mapping replacement reports release failure and retains backing", tags) {
  WorkspaceRuntimeFixture first;
  auto [workspace, product] = first.PublishWorkspace(0);
  REQUIRE(first.runtime.DetachDisplay(workspace));
  SystemImageRuntime second(
      {.device = 0,
       .backend = first.backend,
       .workspace_finalize = [](auto clean, auto, auto destination, auto, auto) {
         test_support::CopyImagePlane(destination, clean);
       }});
  second.Publish(4U, 3U, [](auto, auto, auto) {});
  const auto unmaps = test_support::ImportedImageBufferTestAccess::unmaps;
  test_support::ImportedImageBufferTestAccess::unmap_result = CUDA_ERROR_UNKNOWN;
  CHECK_THROWS(second.PrepareDisplay(second.Completed().revision(), workspace));
  CHECK(workspace->retired());
  CHECK_FALSE(workspace->Contains(
      {product.Borrow().plane(0U).plane().allocation.owner, product.revision()}));
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == unmaps + 1U);
  const auto retirement = second.Retire();
  CHECK_FALSE(retirement.safe_to_destroy);
  CHECK(retirement.failure);
  CHECK(retirement.custody.valid());
  ImageWorkspaceTestAccess::Reset();
}

TEST_CASE("Delayed attached product release reports physical failure through producer custody",
          tags) {
  // CLEANUP-IGNORE: WorkspaceTestFixture already owns this setup; local aliases expose resources used by different interop scenarios.
  test_support::WorkspaceTestFixture resources{true};
  REQUIRE(resources.prepared);
  auto& backend = resources.backend;
  auto& runtime = resources.runtime;
  auto& workspace = resources.workspace;
  auto product = runtime->Completed();
  workspace.reset();
  auto retirement = runtime->Retire();
  REQUIRE_FALSE(retirement.safe_to_destroy);
  REQUIRE(retirement.custody.deferred());
  CHECK_FALSE(retirement.failure);
  CHECK_FALSE(retirement.custody.FinishRetirement().completion_reached);
  runtime.reset();
  std::atomic<std::size_t> notifications{0U};
  retirement.custody.SetRetirementSink(
      std::make_shared<const std::function<void()>>([&] { ++notifications; }));
  const auto cleanup = std::make_exception_ptr(std::runtime_error("late display context failure"));
  backend->FailDeviceBinding(1, cleanup);
  product = {};
  CHECK(notifications.load() != 0U);
  const auto settled = retirement.custody.FinishRetirement();
  CHECK_FALSE(settled.completion_reached);
  CHECK(test_support::ContainsImageFailure(settled.failure, cleanup));
  CHECK_FALSE(retirement.custody.deferred());
  CHECK(retirement.custody.valid());
  retirement.custody.SetRetirementSink({});
}

void check_allocation_release(const ImageWorkspace::Retirement& observation,
                              const ImageWorkspace::Retirement::Result& result,
                              const std::exception_ptr& failure, bool fail_release,
                              std::source_location site = std::source_location::current()) {
  INFO(site.file_name() << ':' << site.line());
  CHECK(test_support::ContainsImageFailure(result.settlement.failure, failure) == fail_release);
  CHECK_FALSE(observation.TakeResult().claimed);
  if (!fail_release) {
    CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 1U);
    CHECK(test_support::ImportedImageBufferTestAccess::allocation_releases == 1U);
  }
}

TEST_CASE("Allocation responsibility transfer is durable across detachment in either order", tags) {
  const bool transfer_first = GENERATE(false, true);
  const bool fail_release = GENERATE(false, true);
  WorkspaceRuntimeFixture fixture;
  auto [workspace, product] = fixture.PublishWorkspace(1);
  product = {};
  auto observation = workspace->ObserveRetirement();
  if (transfer_first) {
    REQUIRE(observation.TransferToProducer());
    CHECK(observation.TransferToProducer());  // One accepted allocation, not two counts.
  }
  REQUIRE(fixture.runtime.DetachDisplay(workspace));
  CHECK(workspace->product_owner() == 0U);
  CHECK(observation.TransferToProducer() == transfer_first);
  auto retirement = fixture.runtime.Retire();
  CHECK(retirement.safe_to_destroy == !transfer_first);
  CHECK(retirement.custody.deferred() == transfer_first);
  std::atomic<unsigned> notifications{0U};
  if (transfer_first)
    retirement.custody.SetRetirementSink(
        std::make_shared<const std::function<void()>>([&] { ++notifications; }));
  const auto failure = std::make_exception_ptr(std::runtime_error("detached allocation cleanup"));
  if (fail_release)
    fixture.backend->FailDeviceBinding(1, failure);
  workspace.reset();
  const auto result = observation.TakeResult();
  REQUIRE(result.complete);
  CHECK(result.claimed == !transfer_first);
  check_allocation_release(observation, result, failure, fail_release);
  if (transfer_first) {
    CHECK(notifications.load() == 1U);
    // CLEANUP-IGNORE: Independent workspace and presentation tests exercise FinishRetirement before different custody, notification and failure assertions.
    const auto settled = retirement.custody.FinishRetirement();
    CHECK(settled.completion_reached == !fail_release);
    CHECK(test_support::ContainsImageFailure(settled.failure, failure) == fail_release);
    CHECK_FALSE(retirement.custody.deferred());
    retirement.custody.SetRetirementSink({});
  }
}

TEST_CASE("Completed transferred allocation failure permits ordinary producer retirement", tags) {
  test_support::WorkspaceTestFixture resources{true};
  REQUIRE(resources.prepared);
  auto& backend = resources.backend;
  auto& runtime = resources.runtime;
  auto& workspace = resources.workspace;
  auto observation = workspace->ObserveRetirement();
  REQUIRE(observation.TransferToProducer());
  REQUIRE(runtime->DetachDisplay(workspace));
  const auto failure =
      std::make_exception_ptr(std::runtime_error("completed display stream failure"));
  backend->FailAfter(FakeImageBackend::FailurePoint::SynchronizeStream, 0U, failure);
  workspace.reset();
  const auto released = observation.TakeResult();
  REQUIRE(released.complete);
  CHECK_FALSE(released.claimed);
  REQUIRE(released.settlement.completion_reached);
  CHECK(test_support::ContainsImageFailure(released.settlement.failure, failure));
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 1U);
  CHECK(test_support::ImportedImageBufferTestAccess::allocation_releases == 1U);
  // The transferred failure is already in the tracker before runtime
  // retirement. The producer's own stream and physical storage are healthy.
  const auto retirement = runtime->Retire();
  CHECK(retirement.safe_to_destroy);
  CHECK(test_support::ContainsImageFailure(retirement.failure, failure));
  CHECK_FALSE(retirement.custody.valid());
  CHECK_FALSE(retirement.custody.deferred());
  runtime.reset();
  CHECK(backend->planes_freed == backend->planes_allocated);
  CHECK(backend->streams_destroyed == 2U);
  CHECK(backend->events_destroyed == backend->events_created);
  CHECK(backend->contexts_destroyed == backend->contexts_created);
}

TEST_CASE(
    "Replaced display attachment cannot accept responsibility from an already retired producer",
    tags) {
  WorkspaceRuntimeFixture fixture;
  auto [prior, product] = fixture.PublishWorkspace(1);
  product = {};
  auto observation = prior->ObserveRetirement();
  auto next = ImageWorkspaceTestAccess::CreateAdmitted(fixture.backend,
                                                       ImageWorkspaceTestAccess::Layout(1));
  REQUIRE(fixture.runtime.PrepareDisplay(fixture.runtime.Completed().revision(), next));
  CHECK(prior->product_owner() == 0U);
  REQUIRE(fixture.runtime.DetachDisplay(next));
  REQUIRE(fixture.runtime.Retire().safe_to_destroy);
  CHECK_FALSE(observation.TransferToProducer());
  prior.reset();
  CHECK(observation.TakeResult().claimed);
}

TEST_CASE("Allocation retirement publishes cleanup before waking and closes late registration",
          tags) {
  // CLEANUP-IGNORE: These independent failure and lifetime parameter axes merely precede the shared backend factory.
  const bool register_late = GENERATE(false, true);
  // CLEANUP-IGNORE: These generated booleans have different test meanings; the shared backend factory already owns backend reset and construction.
  const bool fail_release = GENERATE(false, true);
  auto backend = test_support::ResetImageBackend();
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout());
  auto observation = workspace->ObserveRetirement();
  const auto cleanup = std::make_exception_ptr(std::runtime_error("allocation release binding"));
  std::size_t notifications = 0U;
  auto wake = std::make_shared<const std::function<void()>>([&] { ++notifications; });
  if (!register_late)
    observation.SetWake(wake);
  CHECK(notifications == 0U);
  CHECK_FALSE(observation.TakeResult().complete);
  if (fail_release)
    backend->FailDeviceBinding(1, cleanup);
  workspace.reset();
  if (register_late) {
    CHECK(notifications == 0U);
    observation.SetWake(wake);
  }
  REQUIRE(notifications == 1U);
  const auto released = observation.TakeResult();
  REQUIRE(released.complete);
  CHECK(released.claimed);
  CHECK(released.settlement.completion_reached == !fail_release);
  check_allocation_release(observation, released, cleanup, fail_release);
  observation.SetWake({});
}

TEST_CASE("Late workspace preparation preserves raw and counted read custody", tags) {
  WorkspaceRuntimeFixture fixture;
  auto& runtime = fixture.runtime;
  runtime.Publish(4U, 3U, [](auto clean, auto, auto) {
    *reinterpret_cast<std::byte*>(clean.data) = std::byte{73};
  });
  auto observed = runtime.ObserveWorkspace();
  REQUIRE(observed.product_revision != 0U);
  auto workspace = ImageWorkspaceTestAccess::CreateAdmitted(fixture.display,
                                                            ImageWorkspaceTestAccess::Layout(0));
  auto raw = runtime.Borrow();
  const auto address = raw.plane(0U).plane().data;
  CHECK_FALSE(runtime.PrepareDisplay(observed.product_revision, workspace));
  CHECK_FALSE(runtime.BorrowWorkspace().valid());
  CHECK(raw.plane(0U).plane().data == address);
  raw = {};
  REQUIRE(runtime.PrepareDisplay(observed.product_revision, workspace));
  auto borrowed = runtime.BorrowWorkspace();
  REQUIRE(borrowed.valid());
  CHECK(borrowed.revision() == observed.product_revision);
  auto completion = std::move(borrowed).TakeCompletion();
  CHECK(runtime.PrepareDisplay(observed.product_revision, workspace));
  CHECK_FALSE(runtime.DetachDisplay(workspace));
  completion->Complete();
  completion.reset();
  REQUIRE(runtime.DetachDisplay(workspace));
  REQUIRE(runtime.PrepareDisplay(observed.product_revision, workspace));
  CHECK(runtime.ObserveWorkspace().product_revision == observed.product_revision);
}

TEST_CASE("Workspace observation does not manufacture product availability edges", tags) {
  auto backend = std::make_shared<FakeImageBackend>();
  SystemImageRuntime runtime({.device = 0, .backend = backend});
  runtime.Publish(4U, 3U, [](auto, auto, auto) {});
  std::size_t notifications = 0U;
  runtime.SetOutputAvailableSink([&] { ++notifications; });
  const auto before = notifications;
  const auto observed = runtime.ObserveWorkspace();
  REQUIRE(observed.product_owner != 0U);
  for (unsigned index = 0U; index != 8U; ++index) {
    CHECK(runtime.ObserveWorkspace().product_owner == observed.product_owner);
    CHECK(runtime.ObserveWorkspace().product_revision == observed.product_revision);
    CHECK_FALSE(runtime.BorrowWorkspace().valid());
  }
  CHECK(notifications == before);
  runtime.SetOutputAvailableSink({});
}

struct RawIdentity final {
  std::uint64_t revision;
  CUdeviceptr address;

  static RawIdentity Read(const ImageProductPool::Product& product) {
    return {product.revision(), product.Borrow().plane(0U).plane().data};
  }

  void Check(const ImageProductPool::Product& product,
             std::source_location site = std::source_location::current()) const {
    INFO(site.file_name() << ':' << site.line());
    const auto actual = Read(product);
    CHECK(actual.revision == revision);
    CHECK(actual.address == address);
  }
};

struct DisplayTransfer {
  SystemImageRuntime::CompletedOutput completed;
  const RawIdentity raw = RawIdentity::Read(completed);
  std::shared_ptr<ImageWorkspace> workspace;

  DisplayTransfer(SystemImageRuntime& runtime, const std::shared_ptr<FakeImageBackend>& backend)
      : completed(runtime.Completed()),
        workspace(ImageWorkspaceTestAccess::CreateAdmitted(backend,
                                                           ImageWorkspaceTestAccess::Layout())) {}
};

TEST_CASE(
    "Healthy external workspace products retain exact raw aliases through deferred retirement",
    tags) {
  auto backend = test_support::ResetImageBackend();
  auto runtime = std::make_unique<SystemImageRuntime>(SystemImageRuntimeConfig{
    .device = 0, .backend = backend, .workspace_finalize = [](auto, auto, auto, auto, auto) {}});
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout(0));
  auto candidate = runtime->AcquireOutput();
  runtime->Publish(candidate, 4U, 3U, [](auto clean, auto, auto) {
    *reinterpret_cast<std::byte*>(clean.data) = std::byte{73};
  });
  auto initial = runtime->CommitOutput(std::move(candidate));
  REQUIRE(runtime->PrepareDisplay(initial.revision(), workspace));
  initial = {};
  runtime->Publish(4U, 3U, [](auto clean, auto, auto) {
    *reinterpret_cast<std::byte*>(clean.data) = std::byte{73};
  });
  auto product = runtime->Completed();
  const RawIdentity alias{product.revision(), product.BorrowWorkspace().plane().data};
  workspace.reset();
  auto retirement = runtime->Retire();
  REQUIRE(retirement.custody.deferred());
  CHECK_FALSE(retirement.failure);
  runtime.reset();
  alias.Check(product);
  CHECK(product.BorrowWorkspace().plane().data == alias.address);
  CHECK(*reinterpret_cast<const std::byte*>(alias.address) == std::byte{73});
  product = {};
  const auto settled = retirement.custody.FinishRetirement();
  CHECK(settled.completion_reached);
  CHECK_FALSE(settled.failure);
  CHECK_FALSE(retirement.custody.valid());
  CHECK(backend->contexts_destroyed == 2U);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 2U);
}

TEST_CASE("Workspace counted completion wakes retirement without destroying CUDA in the callback",
          tags) {
  WorkspaceRuntimeFixture fixture;
  auto& runtime = fixture.runtime;
  auto [workspace, product] = fixture.PublishWorkspace(0);
  auto completion = product.BorrowWorkspace().TakeCompletion();
  workspace.reset();
  product = {};
  auto retirement = runtime.Retire();
  REQUIRE(retirement.custody.deferred());
  CHECK_FALSE(retirement.failure);
  std::atomic<std::size_t> notifications{0U};
  retirement.custody.SetRetirementSink(
      std::make_shared<const std::function<void()>>([&] { ++notifications; }));
  const auto before = notifications.load();
  completion->Complete();
  CHECK(notifications.load() == before);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 0U);
  CHECK(fixture.backend->contexts_destroyed == 0U);
  CHECK_FALSE(retirement.custody.FinishRetirement().completion_reached);
  completion.reset();
  CHECK(notifications.load() > before);
  CHECK(retirement.custody.FinishRetirement().completion_reached);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 2U);
}

TEST_CASE("Failed display finalization closes admission and retains complete transfer custody",
          tags) {
  auto backend = test_support::ResetImageBackend();
  const auto initiating =
      std::make_exception_ptr(std::runtime_error("display finalizer failed after transfer"));
  const auto cleanup =
      std::make_exception_ptr(std::runtime_error("display completion unavailable"));
  SystemImageRuntime runtime({.device = 0,
                              .backend = backend,
                              .output_layout = ImageProductLayout::CleanAndSemantic,
                              .workspace_finalize = [&](auto, auto, auto, auto, auto) {
                                backend->FailDeviceBinding(1, cleanup);
                                std::rethrow_exception(initiating);
                              }});
  runtime.Publish(4U, 3U, [](auto, auto, auto) {});
  auto [completed, raw, workspace] = DisplayTransfer(runtime, backend);
  std::exception_ptr failure;
  try {
    static_cast<void>(runtime.PrepareDisplay(completed.revision(), workspace));
  } catch (...) {
    failure = std::current_exception();
  }
  CHECK(test_support::ContainsImageFailure(failure, initiating));
  CHECK(test_support::ContainsImageFailure(failure, cleanup));
  CHECK(workspace->retired());
  raw.Check(completed);
  auto retirement = runtime.Retire();
  CHECK_FALSE(retirement.safe_to_destroy);
  CHECK_FALSE(retirement.custody.deferred());
  CHECK(test_support::ContainsImageFailure(retirement.failure, initiating));
  CHECK(test_support::ContainsImageFailure(retirement.failure, cleanup));
  CHECK(backend->planes_allocated == 4U);
  CHECK(backend->planes_freed == 0U);
  CHECK(backend->pinned_allocated == 2U);
  CHECK(backend->contexts_destroyed == 0U);
  CHECK(backend->streams_destroyed == 0U);
  CHECK(test_support::ImportedImageBufferTestAccess::unmaps == 0U);
}

TEST_CASE(
    "Workspace retirement retains cross-device transfer and raw custody through real finalization",
    "[gpu][workspace][copy]") {
  for (const bool peer : {false, true}) {
    // CLEANUP-IGNORE: Explicit peer-access selection is a test input to distinct cross-device transfer and partial-copy scenarios.
    auto backend = test_support::ResetImageBackend();
    backend->peer_access = peer;
    SystemImageRuntime runtime(
        {.device = 0,
         .backend = backend,
         .output_layout = ImageProductLayout::CleanAndSemantic,
         .workspace_finalize = [](auto clean, auto semantic, auto destination, auto, auto) {
           CHECK(*reinterpret_cast<const std::byte*>(semantic.data) == std::byte{91});
           test_support::CopyImagePlane(destination, clean);
         }});
    runtime.Publish(4U, 3U, [](auto clean, auto semantic, auto) {
      for (const auto& plane : {clean, semantic})
        test_support::Fill(plane, plane.descriptor.kind == ImagePlaneKind::Clean ? 37 : 91);
    });
    auto [completed, raw, workspace] = DisplayTransfer(runtime, backend);
    REQUIRE(runtime.PrepareDisplay(completed.revision(), workspace));
    raw.Check(completed);
    CHECK(completed.BorrowWorkspace().revision() == raw.revision);
    CHECK(*reinterpret_cast<const std::byte*>(completed.BorrowWorkspace().plane().data) ==
          std::byte{37});
    CHECK(backend->peer_copies == (peer ? 2U : 0U));
    CHECK(backend->staged_uploads == (peer ? 0U : 2U));
    CHECK(backend->staged_downloads == (peer ? 0U : 2U));
    workspace.reset();
    auto retirement = runtime.Retire();
    REQUIRE(retirement.custody.deferred());
    CHECK(backend->planes_freed == 0U);
    completed = {};
    CHECK(retirement.custody.FinishRetirement().completion_reached);
    CHECK(backend->planes_freed == 4U);
    CHECK(backend->contexts_destroyed == 2U);
  }
}

TEST_CASE(
    "Shared display content rotates independent producer owners and layouts with bounded transfers",
    "[gpu][workspace][display]") {
  for (const int display_device : {0, 1}) {
    for (const bool peer : {false, true}) {
      for (const bool semantic_first : {false, true}) {
        CAPTURE(display_device, peer, semantic_first);
        auto backend = test_support::ResetImageBackend();
        backend->peer_access = peer;
        DeviceContext display(display_device, backend);
        auto workspace = ImageWorkspaceTestAccess::CreateAdmitted(
            display, ImageWorkspaceTestAccess::Layout(display_device));
        std::array<std::uintptr_t, 2U> producer_contexts{};
        std::array<std::unique_ptr<SystemImageRuntime>, 2U> producers;
        std::array<ImageWorkspaceContent, 2U> contents{};
        for (std::size_t index = 0U; index != producers.size(); ++index) {
          const bool semantic = (index == 0U) == semantic_first;
          producers[index] = std::make_unique<SystemImageRuntime>(SystemImageRuntimeConfig{
            .device = 0,
            .backend = backend,
            .output_layout =
                semantic ? ImageProductLayout::CleanAndSemantic : ImageProductLayout::Clean,
            .workspace_finalize = [&, index, semantic](auto clean, auto semantics, auto destination,
                                                       auto coverage, auto) {
              CHECK(coverage.full_image);
              CHECK(semantics.valid() == semantic);
              if (display_device == 0)
                CHECK(backend->last_bound_context == producer_contexts[index]);
              if (semantic)
                CHECK(*reinterpret_cast<const std::byte*>(semantics.data) == std::byte{91});
              test_support::CopyImagePlane(destination, clean);
            }});
          auto& runtime = *producers[index];
          runtime.BindContext();
          producer_contexts[index] = backend->last_bound_context.load();
          runtime.Publish(4U, 3U, [index](auto clean, auto semantics, auto) {
            test_support::Fill(clean, index == 0U ? 37 : 73);
            if (semantics.valid())
              test_support::Fill(semantics, 91);
          });
          const auto observed = runtime.ObserveWorkspace();
          contents[index] = {observed.product_owner, observed.product_revision};
        }
        REQUIRE(producer_contexts[0U] != producer_contexts[1U]);
        REQUIRE(contents[0U].owner != contents[1U].owner);
        REQUIRE(contents[0U].revision == contents[1U].revision);
        const auto raw_allocations = backend->planes_allocated.load();
        std::size_t warm_allocations = 0U, warm_pinned = 0U;
        for (std::size_t turn = 0U; turn != 8U; ++turn) {
          const auto index = turn % 2U;
          if (turn != 0U) {
            REQUIRE(producers[1U - index]->DetachDisplay(workspace));
            CHECK(workspace->Contains(contents[1U - index]));
          }
          REQUIRE(workspace->ReserveDisplayWrite());
          workspace->InvalidateWrite();
          CHECK_FALSE(workspace->Contains(contents[index]));
          REQUIRE(producers[index]->PrepareDisplay(contents[index].revision, workspace));
          REQUIRE(workspace->Contains(contents[index]));
          CHECK_FALSE(workspace->Contains(contents[1U - index]));
          const auto output = workspace->plane(4U, 3U);
          for (std::uint32_t row = 0U; row != 3U; ++row) {
            const auto* bytes = reinterpret_cast<const std::byte*>(output.data) +
                                row * output.descriptor.pitch_bytes;
            CHECK(std::ranges::all_of(
                std::span{bytes, output.descriptor.row_bytes()}, [index](auto byte) {
                  return byte == (index == 0U ? std::byte{37} : std::byte{73});
                }));
          }
          workspace->CancelDisplayWrite();
          if (turn == 1U) {
            warm_allocations = backend->planes_allocated;
            warm_pinned = backend->pinned_allocated;
          } else if (turn > 1U) {
            CHECK(backend->planes_allocated == warm_allocations);
            CHECK(backend->pinned_allocated == warm_pinned);
          }
        }
        CHECK(backend->same_copies == 0U);
        if (display_device == 0) {
          CHECK(backend->planes_allocated == raw_allocations);
          CHECK(backend->peer_copies == 0U);
          CHECK(backend->staged_downloads == 0U);
          CHECK(backend->staged_uploads == 0U);
        } else {
          CHECK(backend->peer_copies == (peer ? 12U : 0U));
          CHECK(backend->staged_downloads == (peer ? 0U : 12U));
          CHECK(backend->staged_uploads == (peer ? 0U : 12U));
        }
      }
    }
  }
}

TEST_CASE(
    "Display partial coverage requires exact initialized prior content and recovers after failure",
    "[gpu][workspace][display]") {
  auto backend = test_support::ResetImageBackend();
  DeviceContext display(0, backend);
  auto workspace =
      ImageWorkspaceTestAccess::CreateAdmitted(display, ImageWorkspaceTestAccess::Layout(0));
  bool expected_full = true;
  bool fail = false;
  const auto finalize = [&](auto clean, auto, auto destination, auto coverage, auto) {
    CHECK(coverage.full_image == expected_full);
    if (coverage.full_image)
      test_support::CopyImagePlane(destination, clean);
    else
      for (const auto& region : coverage.regions) {
        for (auto row = region.y1; row != region.y2; ++row)
          std::memcpy(reinterpret_cast<std::byte*>(destination.data) +
                          row * destination.descriptor.pitch_bytes + region.x1 * 4U,
                      reinterpret_cast<const std::byte*>(clean.data) +
                          row * clean.descriptor.pitch_bytes + region.x1 * 4U,
                      static_cast<std::size_t>(region.x2 - region.x1) * 4U);
      }
    if (fail)
      throw std::runtime_error("partial display submission failed");
  };
  SystemImageRuntime runtime({.device = 0,
                              .backend = backend,
                              .output_layout = ImageProductLayout::CleanAndSemantic,
                              .workspace_finalize = finalize});
  const FillFakePlanes fill{.clean = 37};
  runtime.Publish(2U, 2U, fill);
  REQUIRE(runtime.PrepareDisplay(runtime.Completed().revision(), workspace));
  auto previous = runtime.ObserveWorkspace();
  const std::array<ImageWorkspaceRegion, 1U> regions{{{0, 0, 1, 1}}};
  auto candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, 2U, 2U, [](auto clean, auto, auto) {
    std::memset(reinterpret_cast<void*>(clean.data), 73, 4U);
  });
  CHECK_FALSE(workspace->Contains({previous.product_owner, previous.product_revision}));
  const auto commit_partial = [&] {
    runtime.FinalizeWorkspace(candidate, {workspace->identity(),
                                          regions,
                                          false,
                                          {previous.product_owner, previous.product_revision}});
    return runtime.CommitOutput(std::move(candidate));
  };
  expected_full = false;
  auto completed = commit_partial();
  auto pixels = workspace->plane(2U, 2U);
  CHECK(*reinterpret_cast<const std::byte*>(pixels.data) == std::byte{73});
  CHECK(*(reinterpret_cast<const std::byte*>(pixels.data) + 4U) == std::byte{37});
  previous = runtime.ObserveWorkspace();
  completed = {};
  candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, 2U, 2U, fill);
  fail = true;
  CHECK_THROWS(
      runtime.FinalizeWorkspace(candidate, {workspace->identity(),
                                            regions,
                                            false,
                                            {previous.product_owner, previous.product_revision}}));
  CHECK_FALSE(workspace->Contains({previous.product_owner, candidate.revision()}));
  fail = false;
  expected_full = true;
  completed = commit_partial();
  previous = runtime.ObserveWorkspace();
  completed = {};
  candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, 4U, 3U, fill);
  completed = commit_partial();
  CHECK(workspace->Contains({previous.product_owner, completed.revision()}));
  previous = runtime.ObserveWorkspace();
  completed = {};
  candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, 4U, 3U, fill);
  candidate = {};
  CHECK_FALSE(workspace->Contains({previous.product_owner, previous.product_revision}));
  candidate = runtime.AcquireOutput();
  runtime.PublishRetained(candidate, 4U, 3U, fill);
  completed = commit_partial();
  REQUIRE(runtime.DetachDisplay(workspace));
  SystemImageRuntime replacement({.device = 0,
                                  .backend = backend,
                                  .output_layout = ImageProductLayout::CleanAndSemantic,
                                  .workspace_finalize = finalize});
  replacement.Publish(4U, 3U, fill);
  REQUIRE(workspace->ReserveDisplayWrite());
  workspace->InvalidateWrite();
  REQUIRE(replacement.PrepareDisplay(replacement.Completed().revision(), workspace));
  workspace->CancelDisplayWrite();
}

TEST_CASE(
    "Display remapping retries preserve raw products through partial construction and cancellation",
    "[gpu][workspace][display]") {
  for (const auto point :
       {FakeImageBackend::FailurePoint::None, FakeImageBackend::FailurePoint::CreateStream,
        FakeImageBackend::FailurePoint::CreateEvent}) {
    CAPTURE(point);
    auto backend = test_support::ResetImageBackend();
    {
      DeviceContext display(0, backend);
      auto workspace =
          ImageWorkspaceTestAccess::CreateAdmitted(display, ImageWorkspaceTestAccess::Layout(0));
      SystemImageRuntime runtime(
          {.device = 0,
           .backend = backend,
           .workspace_finalize = [](auto clean, auto, auto destination, auto coverage, auto) {
             CHECK(coverage.full_image);
             test_support::CopyImagePlane(destination, clean);
           }});
      runtime.Publish(4U, 3U, FillFakePlanes{.clean = 73});
      const auto observed = runtime.ObserveWorkspace();
      const ImageWorkspaceContent content{observed.product_owner, observed.product_revision};
      const auto raw = runtime.Borrow().plane(0U).plane().data;
      REQUIRE(workspace->ReserveDisplayWrite());
      workspace->InvalidateWrite();
      if (point == FakeImageBackend::FailurePoint::None)
        ImageWorkspaceTestAccess::alias_failure =
            std::make_exception_ptr(std::runtime_error("alias import failed"));
      else
        backend->FailAfter(point);
      CHECK_THROWS(runtime.PrepareDisplay(content.revision, workspace));
      CHECK_FALSE(workspace->Contains(content));
      CHECK(runtime.Borrow().plane(0U).plane().data == raw);
      CHECK(*reinterpret_cast<const std::byte*>(raw) == std::byte{73});
      workspace->CancelDisplayWrite();
      ImageWorkspaceTestAccess::alias_failure = {};
      REQUIRE(workspace->ReserveDisplayWrite());
      workspace->InvalidateWrite();
      REQUIRE(runtime.PrepareDisplay(content.revision, workspace));
      CHECK(workspace->Contains(content));
      workspace->CancelDisplayWrite();
      const auto maps = ImageWorkspaceTestAccess::initialized;
      const auto events = backend->events_created.load();
      REQUIRE(workspace->ReserveDisplayWrite());
      workspace->CancelDisplayWrite();
      REQUIRE(workspace->Contains(content));
      REQUIRE(runtime.PrepareDisplay(content.revision, workspace));
      CHECK(ImageWorkspaceTestAccess::initialized == maps);
      CHECK(backend->events_created == events);
    }
    CHECK(backend->contexts_destroyed == backend->contexts_created);
    CHECK(backend->events_destroyed == backend->events_created);
    CHECK(backend->planes_freed == backend->planes_allocated);
  }
}

TEST_CASE(
    "Repeated direct display handoffs reuse private high-water storage and preserve raw pixels",
    "[gpu][workspace][display]") {
  WorkspaceRuntimeFixture fixture;
  auto [workspace, product] = fixture.PublishWorkspace(0);
  std::size_t warm_allocations = 0U;
  for (unsigned turn = 0U; turn != 5U; ++turn) {
    const auto revision = product.revision();
    auto raw = product.Borrow();
    const auto owner = raw.plane(0U).plane().allocation.owner;
    CHECK_FALSE(fixture.runtime.DetachDisplay(workspace));
    raw = {};
    REQUIRE(fixture.runtime.DetachDisplay(workspace));
    CHECK(workspace->Contains({owner, revision}));
    CHECK(*reinterpret_cast<const std::byte*>(product.Borrow().plane(0U).plane().data) ==
          std::byte{37});
    REQUIRE(fixture.runtime.PrepareDisplay(revision, workspace));
    auto candidate = fixture.runtime.TryAcquireOutput(product);
    REQUIRE(candidate.valid());
    fixture.runtime.PublishRetained(candidate, 4U, 3U, [](auto, auto, auto) {});
    product = fixture.runtime.CommitOutput(std::move(candidate));
    CHECK(*reinterpret_cast<const std::byte*>(product.Borrow().plane(0U).plane().data) ==
          std::byte{37});
    if (turn == 0U)
      warm_allocations = fixture.backend->planes_allocated;
    else
      CHECK(fixture.backend->planes_allocated == warm_allocations);
  }
}

TEST_CASE("Workspace transfer routes preserve independent source and receiver pitch guards",
          "[gpu][workspace][copy]") {
  auto backend = std::make_shared<FakeImageBackend>();
  backend->pitch_padding_bytes = 16U;
  SystemImageRuntime source(
      {.device = 0, .backend = backend, .output_layout = ImageProductLayout::CleanAndSemantic});
  source.Publish(4U, 3U, [](auto clean, auto semantic, auto) {
    for (const auto& plane : {clean, semantic}) {
      for (std::uint32_t row = 0U; row < plane.descriptor.height; ++row)
        std::memset(reinterpret_cast<std::byte*>(plane.data) + row * plane.descriptor.pitch_bytes,
                    plane.descriptor.kind == ImagePlaneKind::Clean ? 29 : 78,
                    plane.descriptor.row_bytes());
    }
  });
  backend->pitch_padding_bytes = 32U;
  for (const int device : {0, 1, 2}) {
    backend->peer_access = device == 1;
    SystemImageRuntime receiver({.device = device,
                                 .backend = backend,
                                 .output_layout = ImageProductLayout::CleanAndSemantic});
    receiver.Publish(4U, 3U, FillFakePlanes{.clean = 219, .semantic = 219});
    const auto paths = receiver.CopyFrom(source.Borrow());
    const auto expected = device == 0   ? ImageCopyPath::SameDevice
                          : device == 1 ? ImageCopyPath::Peer
                                        : ImageCopyPath::PinnedStaging;
    CHECK(paths[0U] == expected);
    CHECK(paths[1U] == expected);
    auto read = receiver.Borrow();
    for (std::size_t index = 0U; index != read.plane_count(); ++index) {
      const auto plane = read.plane(index).plane();
      REQUIRE(plane.descriptor.pitch_bytes == 48U);
      for (std::uint32_t row = 0U; row < plane.descriptor.height; ++row) {
        const auto* bytes =
            reinterpret_cast<const std::uint8_t*>(plane.data) + row * plane.descriptor.pitch_bytes;
        for (std::size_t byte = 0U; byte < plane.descriptor.pitch_bytes; ++byte)
          CHECK(bytes[byte] ==
                (byte < plane.descriptor.row_bytes() ? (index == 0U ? 29U : 78U) : 219U));
      }
    }
  }
}

TEST_CASE(
    "Cross-device display damage copies cropped planes and matches complete raw composition",
    // CLEANUP-IGNORE: This case and Live camera retirement share only the Catch parameter grid.
    "[gpu][workspace][copy]") {
  // CLEANUP-IGNORE: Peer, semantic and copy capabilities are independent inputs unrelated to Live camera retirement flags.
  const bool peer = GENERATE(false, true);
  const bool semantic = GENERATE(false, true);
  const bool capability_copy = GENERATE(false, true);
  CAPTURE(peer, semantic, capability_copy);
  auto backend = test_support::ResetImageBackend();
  backend->peer_access = peer;
  backend->pitch_padding_bytes = 13U;
  DeviceContext producer(0, backend), receiver(1, backend);
  ImageStream source_stream(producer), receiver_stream(receiver);
  const auto product_layout =
      semantic ? ImageProductLayout::CleanAndSemantic : ImageProductLayout::Clean;
  ImageProductBuffer source(producer, product_layout), full_copy(receiver, product_layout);
  auto layout = ImageWorkspaceTestAccess::Layout();
  layout.offset_bytes = 128U;
  auto workspace = ImageWorkspaceTestAccess::Create(receiver, layout);
  workspace->Admit(workspace->identity(), layout.device_incarnation);
  const auto display = workspace->plane(4U, 3U);
  std::memset(reinterpret_cast<void*>(display.data - layout.offset_bytes), 219,
              layout.required_allocation_bytes);
  std::array<std::array<std::uint8_t, 48U>, 2U> pixels{};
  for (std::size_t plane = 0; plane != pixels.size(); ++plane)
    for (std::size_t byte = 0; byte != pixels[plane].size(); ++byte)
      pixels[plane][byte] = byte % 4U == 3U ? (plane == 0U ? 113U : 255U)
                                            : static_cast<std::uint8_t>(byte + plane * 53U);
  std::uint32_t width = 4U, height = 3U;
  const auto publish = [&] {
    source.Publish(source_stream, width, height, [&](auto clean, auto overlay, auto) {
      for (const auto& plane : {clean, overlay}) {
        if (!plane.valid())
          continue;
        const auto index = plane.descriptor.kind == ImagePlaneKind::Clean ? 0U : 1U;
        for (std::uint32_t y = 0; y != height; ++y)
          std::memcpy(reinterpret_cast<std::byte*>(plane.data) + y * plane.descriptor.pitch_bytes,
                      pixels[index].data() + y * 16U, width * 4U);
      }
    });
  };
  const auto finalizer = test_support::FakeWorkspaceFinalizer(backend);
  const auto compare = [&] {
    backend->record_transfers = false;
    static_cast<void>(full_copy.CopyFrom(receiver_stream, source.Borrow()));
    auto complete = full_copy.Borrow();
    std::array<std::uint8_t, 192U> reference{};
    auto target = display;
    target.data = reinterpret_cast<CUdeviceptr>(reference.data());
    target.descriptor.width = width;
    target.descriptor.height = height;
    ImageWorkspaceFinalizeCoverage complete_image{};
    finalizer(complete.plane(0U).plane(), semantic ? complete.plane(1U).plane() : ImagePlaneView{},
              target, complete_image, 0U);
    // Model the unchanged browser delivery boundary: direct reads use the
    // completed source; capability delivery copies its entire retained capacity.
    std::vector<std::uint8_t> sampled;
    const auto* visible = reinterpret_cast<const std::uint8_t*>(display.data);
    if (capability_copy) {
      sampled.resize(layout.required_allocation_bytes);
      std::memcpy(sampled.data(), reinterpret_cast<const void*>(display.data - layout.offset_bytes),
                  sampled.size());
      visible = sampled.data() + layout.offset_bytes;
    }
    for (std::uint32_t y = 0; y != height; ++y) {
      const auto* actual = visible + y * display.descriptor.pitch_bytes;
      for (std::uint32_t x = 0; x != width * 4U; ++x) {
        CHECK(actual[x] == reference[y * target.descriptor.pitch_bytes + x]);
        CHECK(actual[x] == pixels[semantic ? 1U : 0U][y * 16U + x]);
        for (std::size_t plane = 0; plane != complete.plane_count(); ++plane) {
          const auto raw = complete.plane(plane).plane();
          CHECK(*(reinterpret_cast<const std::uint8_t*>(raw.data) + y * raw.descriptor.pitch_bytes +
                  x) == pixels[plane][y * 16U + x]);
        }
      }
    }
    const auto* allocation =
        reinterpret_cast<const std::uint8_t*>(display.data - layout.offset_bytes);
    for (std::size_t offset = 0; offset != layout.required_allocation_bytes; ++offset) {
      if (offset >= layout.offset_bytes && offset < layout.offset_bytes + layout.pitch_bytes * 3U &&
          (offset - layout.offset_bytes) % layout.pitch_bytes < 16U)
        continue;
      CHECK(allocation[offset] == 219U);
    }
  };
  std::array<CUdeviceptr, 2U> receiver_bases{};
  const auto finalize = [&](ImageWorkspaceCoverage coverage, const std::size_t expected_bytes,
                            std::span<const ImageWorkspaceRegion> expected_regions = {}) {
    std::array<ImagePlaneView, 2U> originals{};
    {
      const auto read = source.Borrow();
      for (std::size_t index = 0U; index != read.plane_count(); ++index)
        originals[index] = read.plane(index).plane();
    }
    const std::array<ImageWorkspaceRegion, 1U> whole{
      {{0, 0, static_cast<int>(width), static_cast<int>(height)}}};
    if (expected_regions.empty() && expected_bytes != 0U)
      expected_regions = whole;
    backend->record_transfers = true;
    static_cast<void>(backend->TakeTransfers());
    workspace->Finalize(
        source.Borrow(), coverage,
        [&](auto clean, auto overlay, auto destination, auto submitted, auto stream) {
          std::size_t finalized_bytes = 0U;
          if (submitted.full_image)
            finalized_bytes = width * height * 4U;
          else {
            CHECK(submitted.regions.size() <= 8U);
            for (const auto region : submitted.regions) {
              const auto left = std::clamp(region.x1, 0, static_cast<int>(width)),
                         right = std::clamp(region.x2, 0, static_cast<int>(width));
              const auto top = std::clamp(region.y1, 0, static_cast<int>(height)),
                         bottom = std::clamp(region.y2, 0, static_cast<int>(height));
              if (left < right && top < bottom)
                finalized_bytes += static_cast<std::size_t>(right - left) * (bottom - top) * 4U;
            }
          }
          CHECK(finalized_bytes == expected_bytes);
          finalizer(clean, overlay, destination, submitted, stream);
        });
    REQUIRE(workspace->revision() == source.revision());
    const auto transfers = backend->TakeTransfers();
    std::size_t downloaded = 0U, uploaded = 0U;
    std::size_t source_index = 0U, destination_index = 0U;
    const auto check_view = [&](ImagePlaneView view, const bool input, std::size_t& ordinal) {
      REQUIRE_FALSE(expected_regions.empty());
      const auto plane_index = ordinal / expected_regions.size();
      const auto region = expected_regions[ordinal++ % expected_regions.size()];
      CHECK(view.descriptor.width == static_cast<std::uint32_t>(region.x2 - region.x1));
      CHECK(view.descriptor.height == static_cast<std::uint32_t>(region.y2 - region.y1));
      REQUIRE(plane_index < (semantic ? 2U : 1U));
      if (!input && receiver_bases[plane_index] == 0U)
        receiver_bases[plane_index] = view.data;
      const auto base = input ? originals[plane_index].data : receiver_bases[plane_index];
      CHECK(view.data == base + static_cast<std::size_t>(region.y1) * view.descriptor.pitch_bytes +
                             static_cast<std::size_t>(region.x1) * 4U);
    };
    for (const auto& transfer : transfers) {
      CHECK(transfer.path == (peer ? ImageCopyPath::Peer : ImageCopyPath::PinnedStaging));
      if (transfer.source.valid()) {
        check_view(transfer.source, true, source_index);
        downloaded += transfer.source.descriptor.row_bytes() * transfer.source.descriptor.height;
        CHECK(transfer.source.descriptor.pitch_bytes == 29U);
      }
      if (transfer.destination.valid()) {
        check_view(transfer.destination, false, destination_index);
        uploaded +=
            transfer.destination.descriptor.row_bytes() * transfer.destination.descriptor.height;
        CHECK(transfer.destination.descriptor.pitch_bytes == (semantic ? 45U : 64U));
      }
    }
    CHECK(downloaded == expected_bytes * (semantic ? 2U : 1U));
    CHECK(uploaded == downloaded);
    CHECK(source_index == expected_regions.size() * (semantic ? 2U : 1U));
    CHECK(destination_index == source_index);
    compare();
  };
  publish();
  backend->pitch_padding_bytes = 29U;
  finalize({}, 48U);
  const auto warm = workspace->StorageFootprint();
  const std::array<ImageWorkspaceRegion, 2U> disjoint{{{0, 0, 1, 1}, {3, 2, 9, 7}}};
  auto baseline = workspace->Content();
  ImageWorkspaceDamage history;
  history.Record(baseline, {});
  for (auto& plane : pixels) {
    plane[0] = 99U;
    plane[44] = 171U;
  }
  publish();
  const std::array<ImageWorkspaceRegion, 2U> copied_disjoint{{{0, 0, 1, 1}, {3, 2, 4, 3}}};
  const auto current_content = [&] {
    const auto read = source.Borrow();
    return ImageWorkspaceContent{read.plane(0U).plane().allocation.owner,
                                 read.plane(0U).revision()};
  };
  history.Record(current_content(),
                 {.regions = disjoint, .full_image = false, .baseline = baseline});
  finalize(history.Since(baseline, current_content(), workspace->identity()), 8U, copied_disjoint);
  CHECK(workspace->StorageFootprint().device_bytes == warm.device_bytes);
  CHECK(workspace->StorageFootprint().pinned_bytes == warm.pinned_bytes);
  baseline = workspace->Content();
  publish();
  history.Record(current_content(), {.full_image = false, .baseline = baseline});
  finalize(history.Since(baseline, current_content(), workspace->identity()), 0U);
  baseline = workspace->Content();
  const std::array<ImageWorkspaceRegion, 2U> clipped{{{-7, -4, 2, 1}, {9, 9, 12, 12}}};
  for (auto& plane : pixels)
    plane[4] = 81U;
  publish();
  const std::array<ImageWorkspaceRegion, 1U> copied_clipped{{{0, 0, 2, 1}}};
  finalize({workspace->identity(), clipped, false, baseline}, 8U, copied_clipped);
  baseline = workspace->Content();
  width = 2U;
  height = 2U;
  publish();
  finalize({workspace->identity(), {}, false, baseline}, 0U);
  baseline = workspace->Content();
  width = 4U;
  height = 3U;
  publish();
  finalize({workspace->identity(), {}, false, baseline}, 48U);
  for (const int invalid : {0, 1, 2}) {
    baseline = workspace->Content();
    if (invalid == 1)
      ++baseline.owner;
    if (invalid == 2)
      ++baseline.revision;
    publish();
    finalize({workspace->identity() + (invalid == 0 ? 1U : 0U), {}, false, baseline}, 48U);
  }
  baseline = workspace->Content();
  publish();
  history.Record(current_content(),
                 {.regions = disjoint, .full_image = false, .baseline = baseline});
  const auto failed_coverage = history.Since(baseline, current_content(), workspace->identity());
  backend->FailAfter(FakeImageBackend::FailurePoint::Copy, peer ? 1U : 2U);
  CHECK_THROWS(workspace->Finalize(source.Borrow(), failed_coverage, finalizer));
  CHECK_FALSE(workspace->Content().valid());
  finalize(failed_coverage, 48U);
  CHECK(workspace->Settle().completion_reached);
}

TEST_CASE("Alternating displays accumulate skipped damage and recover from history overflow",
          "[gpu][workspace][copy]") {
  // CLEANUP-IGNORE: The shared backend reset precedes an explicit peer-access input to independent damage-history and transfer-settlement tests.
  const bool peer = GENERATE(false, true);
  auto backend = test_support::ResetImageBackend();
  backend->peer_access = peer;
  DeviceContext producer(0, backend), display(1, backend);
  ImageStream stream(producer);
  ImageProductBuffer product(producer, ImageProductLayout::CleanAndSemantic);
  std::array<std::shared_ptr<ImageWorkspace>, 2U> workspaces;
  for (auto& workspace : workspaces) {
    workspace =
        ImageWorkspaceTestAccess::CreateAdmitted(display, ImageWorkspaceTestAccess::Layout());
  }
  ImageWorkspaceDamage history;
  std::array<std::uint8_t, 48U> expected{};
  const auto content = [&] {
    const auto read = product.Borrow();
    return ImageWorkspaceContent{read.plane(0U).plane().allocation.owner,
                                 read.plane(0U).revision()};
  };
  const auto compose = test_support::FakeWorkspaceFinalizer(backend);
  const auto present = [&](std::size_t slot, bool full) {
    auto& workspace = workspaces[slot];
    const auto coverage = history.Since(workspace->Content(), content(), workspace->identity());
    CHECK(coverage.full_image == full);
    workspace->Finalize(product.Borrow(), coverage, compose);
    REQUIRE(workspace->Content() == content());
    const auto plane = workspace->plane(4U, 3U);
    for (std::size_t y = 0U; y != 3U; ++y)
      for (std::size_t x = 0U; x != 16U; ++x)
        CHECK(*(reinterpret_cast<const std::uint8_t*>(plane.data) +
                y * plane.descriptor.pitch_bytes + x) == expected[y * 16U + x]);
  };
  product.Publish(stream, 4U, 3U, FillFakePlanes{.clean = 0, .semantic = 0});
  history.Record(content(), {});
  present(0U, true);
  present(1U, true);
  const auto change = [&](std::uint8_t value, int x = 1, int y = 1) {
    const auto baseline = content();
    const std::array<ImageWorkspaceRegion, 1U> region{{{x, y, x + 1, y + 1}}};
    expected[static_cast<std::size_t>(y) * 16U + x * 4U] = value;
    product.Publish(stream, 4U, 3U, [value, x, y](auto clean, auto, auto) {
      *(reinterpret_cast<std::uint8_t*>(clean.data) + y * clean.descriptor.pitch_bytes + x * 4U) =
          value;
    });
    history.Record(content(), {.regions = region, .full_image = false, .baseline = baseline});
  };
  change(37U, 0, 0);
  present(0U, false);
  change(73U, 3, 2);
  present(1U, false);
  change(99U);
  present(0U, false);
  for (std::uint8_t value = 100U; value != 170U; ++value)
    change(value);
  present(1U, true);
  present(0U, true);
  change(201U);
  present(1U, false);
}

TEST_CASE(
    "Partial display copies retain raw reads until transfer settlement and scratch until "
    "finalization",
    "[gpu][workspace][copy]") {
  // CLEANUP-IGNORE: The shared backend reset precedes an explicit peer-access input to independent damage-history and transfer-settlement tests.
  const bool peer = GENERATE(false, true);
  // CLEANUP-IGNORE: Explicit peer-access selection is a test input to distinct cross-device transfer and partial-copy scenarios.
  auto backend = test_support::ResetImageBackend();
  backend->peer_access = peer;
  SystemImageRuntime source(
      {.device = 0, .backend = backend, .output_layout = ImageProductLayout::CleanAndSemantic});
  auto workspace =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout());
  const auto publish = [&] {
    source.Publish(4U, 3U, FillFakePlanes{.clean = 0, .semantic = 0});
  };
  const auto finalize = test_support::FakeWorkspaceFinalizer(backend);
  publish();
  workspace->Finalize(source.Borrow(), {}, finalize);
  const auto baseline = workspace->Content();
  publish();
  auto blocked = backend->HoldStreamSettlements("partial display receiver settlement");
  backend->defer_notifications = true;
  auto copying = test::launch_async([&] {
    const std::array<ImageWorkspaceRegion, 2U> regions{{{0, 0, 1, 1}, {3, 2, 4, 3}}};
    ImageWorkspaceDamage history;
    const auto current = [&] {
      const auto read = source.Borrow();
      return ImageWorkspaceContent{read.plane(0U).plane().allocation.owner,
                                   read.plane(0U).revision()};
    }();
    history.Record(current, {.regions = regions, .full_image = false, .baseline = baseline});
    workspace->Finalize(source.Borrow(), history.Since(baseline, current, workspace->identity()),
                        finalize);
  });
  test::AwaitedTestGate release(*blocked, 2s);
  auto completed = source.Completed();
  CHECK_FALSE(source.TryAcquireOutput(completed).valid());
  blocked->Release();
  test::await_test_future(copying, "partial display receiver copy");
  CHECK(workspace->ObserveAccess().completion_pending);
  CHECK_FALSE(workspace->Contains(baseline));
  CHECK_FALSE(workspace->ReserveWrite());
  CHECK(backend->planes_freed == 0U);
  // This source is deliberately unattached: its read ends at receiver copy
  // settlement, while the independent workspace still retains its scratch.
  CHECK(source.TryAcquireOutput(completed).valid());
  backend->CompleteNotifications();
  const auto settled = workspace->Settle();
  REQUIRE(settled.completion_reached);
  REQUIRE_FALSE(settled.failure);
  CHECK_FALSE(workspace->ObserveAccess().completion_pending);
}

TEST_CASE("Workspace layout rejects overflow and inconsistent subresource bounds", tags) {
  ImageWorkspaceLayout layout{.device_incarnation = 7U,
                              .device_uuid = {1U},
                              .device = 0,
                              .width = 4U,
                              .height = 3U,
                              .pitch_bytes = 32U,
                              .offset_bytes = 128U,
                              .required_allocation_bytes = 256U,
                              .alignment_bytes = 64U};
  REQUIRE(layout.valid());
  auto invalid = layout;
  invalid.offset_bytes = std::numeric_limits<std::size_t>::max() - 1U;
  CHECK_FALSE(invalid.valid());
  invalid = layout;
  invalid.required_allocation_bytes = 128U;
  CHECK_FALSE(invalid.valid());
  invalid = layout;
  invalid.pitch_bytes = 15U;
  CHECK_FALSE(invalid.valid());
  invalid = layout;
  invalid.device_uuid = {};
  CHECK_FALSE(invalid.valid());
  invalid = layout;
  invalid.alignment_bytes = 3U;
  CHECK_FALSE(invalid.valid());
  ImportedImageBuffer allocation;
  std::string error;
  auto backend = std::make_shared<FakeImageBackend>();
  DeviceContext context(0, backend);
  invalid = layout;
  invalid.offset_bytes = std::numeric_limits<std::size_t>::max();
  CHECK_FALSE(allocation.Import(context, {}, invalid, 1U, &error));
  CHECK_FALSE(allocation.owns_resources());
}

TEST_CASE("Typed peer display retains exact pixels and bounded custody across both GPUs",
          "[gpu][workspace][dma_edits][hardware]") {
  std::optional<ImageReadReceipt> receipt;
  if (test::checked_cuda_device_count() < 2)
    SKIP("Two CUDA devices unavailable");
  const int device = GENERATE(0, 1);
  const bool reject = GENERATE(false, true);
  CAPTURE(device, reject);
  test_support::DmaPoolFixture dma(device);
  auto& origin = dma.pool;
  auto* destination = dma.session.Find(1 - device);
  REQUIRE(destination);
  const auto& context = origin.context();
  test_support::VulkanWorkspaceFixture allocation(1 - device, 5, 3);
  auto layout = allocation.layout();
  layout.direct_sampling = true;
  auto workspace = ImageWorkspace::Create(context, layout);
  workspace->ConfigurePeerOutput(*destination);
  REQUIRE(workspace->QueueAllocation(allocation.Export()));
  workspace->Admit(workspace->identity(), layout.device_incarnation);
  context.Bind();
  const DmaRequest request{
    .key = {.generation = 17, .useful_bytes = 48},
    .view = {{SourceLayout::Packed, SourceChannels::Rgb, SourceElement::U8, 5, 3, 15}, 0, 48},
    .padded_bytes = kDmaSlotBytes,
    .producer = DmaProducer::Cuda};
  auto writer = origin.Reserve(request);
  REQUIRE(writer);
  const auto access = writer.Submit();
  std::array<std::uint8_t, 48> expected{};
  for (unsigned index = 0; index < 45; ++index)
    expected[index] = static_cast<std::uint8_t>(index * 5U);
  const auto read_verified_source = [&](const ImageSourceBinding& image) {
    image.pool()->context().Bind();
    std::array<std::uint8_t, 48> actual{};
    REQUIRE(cuMemcpyDtoH(actual.data(), image.clean().data, actual.size()) == CUDA_SUCCESS);
    CHECK(actual == expected);
    return actual;
  };
  REQUIRE(cuMemcpyHtoD(access.address, expected.data(), expected.size()) == CUDA_SUCCESS);
  auto reader = DmaImageRead::Retain<DmaImageRead>(
      &origin,
      writer.PublishAndRead(
          {.original = true, .visible = true, .valid_payload = true, .initialized_bytes = 48}),
      access.address);
  static bool reject_after_write{};
  reject_after_write = reject;
  ImageSourceBinding retained;
  ImageStream stream(context);
  auto products =
      std::make_unique<ImageProductPool>(context, ImageProductLayout::CleanAndSemantic, 2);
  const auto legacy = [](auto, auto, auto, auto, auto) {
    FAIL("typed peer image used ordinary transfer");
  };
  for (std::uint64_t revision = 1; revision <= (reject ? 1 : 3); ++revision) {
    auto candidate = products->Acquire();
    candidate.BindSource(
        {.read = reader,
         .view = request.view,
         .convert = [](ImagePlaneView clean, ImagePlaneView target, std::uintptr_t handle) {
           REQUIRE(target.descriptor.format == ImageFormat::Rgb8);
           REQUIRE(ncclMmltkWriteRectangle(reinterpret_cast<const std::uint8_t*>(clean.data),
                                           reinterpret_cast<std::uint8_t*>(target.data), 15, 15, 3,
                                           reinterpret_cast<cudaStream_t>(handle)) == cudaSuccess);
           if (reject_after_write)
             throw std::runtime_error("submitted peer image refused");
         }});
    candidate.ObserveRelease(std::make_shared<ImageReadObserver::element_type>(
        [&](ImageReadReceipt observed) { receipt = observed; }));
    ImagePlaneView semantic;
    products->PublishRetained(stream, candidate, 5, 3, revision,
                              [&](auto, ImagePlaneView layer, auto) {
                                semantic = layer;
                                stream.ClearPlane(layer);
                              });
    candidate.RememberTransparentSemantic(semantic);
    auto product = products->Commit(std::move(candidate));
    if (reject) {
      CHECK_THROWS_WITH(products->PrepareDisplay(stream, revision, workspace, legacy),
                        "submitted peer image refused");
      const auto settled = products->SettleWorkspaces();
      if (settled.failure)
        std::rethrow_exception(settled.failure);
      CHECK(settled.completion_reached);
      CHECK(origin.available());
      CHECK(destination->available());
      break;
    }
    if (!products->PrepareDisplay(stream, revision, workspace, legacy)) {
      const auto settled = products->SettleWorkspaces();
      if (settled.failure)
        std::rethrow_exception(settled.failure);
      REQUIRE(settled.completion_reached);
      REQUIRE_FALSE(settled.failure);
      REQUIRE(products->PrepareDisplay(stream, revision, workspace, legacy));
    }
    auto sampled = workspace->SampledSource();
    REQUIRE(sampled.sampleable());
    CHECK(sampled.pool()->backing() == destination->backing());
    CHECK(sampled.read->lease.grant().initialized_bytes == 48);
    CHECK_FALSE(destination->Latest());
    auto actual = read_verified_source(sampled);
    context.Bind();
    REQUIRE(cuMemcpyDtoH(actual.data(), access.address, actual.size()) == CUDA_SUCCESS);
    CHECK(actual == expected);
    retained = std::move(sampled);
    WorkspaceAccessPeer peer(workspace);
    REQUIRE(peer.Acquire(peer.Access(), revision));
    workspace->ObserveSubmission(revision, revision, revision);
    REQUIRE(receipt);
    CHECK(receipt->submission);
    CHECK(receipt->peer);
    CHECK(receipt->sampled);
    CHECK_FALSE(receipt->edited);
    CHECK(receipt->sampled_epoch == destination->backing().epoch);
    CHECK(receipt->sampled_epoch != origin.backing().epoch);
    workspace->CompleteRead(revision, revision, revision);
    CHECK_FALSE(receipt->submission);
    CHECK(receipt->peer);
  }
  products.reset();
  workspace.reset();
  if (retained.read) {
    REQUIRE(retained.sampleable());
    static_cast<void>(read_verified_source(retained));
  }
}

TEST_CASE(
    "Typed source display distinguishes shared clean reads, exclusive edits and final physical "
    "release",
    "[gpu][workspace][dma_edits][hardware]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  test_support::DmaPoolFixture dma;
  auto* pool = &dma.pool;
  const auto& context = pool->context();
  const auto epoch = pool->BeginProducer();
  test::ScopedTestCleanup stop([&] { static_cast<void>(pool->WithdrawProducer(epoch)); });
  test_support::VulkanWorkspaceFixture allocation(0, 4U, 3U);
  auto layout = allocation.layout();
  layout.direct_sampling = true;
  auto workspace = allocation.Admit(context, layout);
  const DmaRequest request{
    .key = {.generation = 17, .useful_bytes = 128},
    .view = {{SourceLayout::Packed, SourceChannels::Bgr, SourceElement::U8, 8, 4, 32}, 0, 128},
    .padded_bytes = kDmaSlotBytes,
    .producer = DmaProducer::Cuda,
    .producer_epoch = epoch};
  const auto unexpected_conversion = [](ImagePlaneView, ImagePlaneView, std::uintptr_t) {
    FAIL("unexpected clean conversion");
  };
  SECTION("Pitch padding requires initialized producer coverage") {
    auto padded = pool->Reserve(request);
    REQUIRE(padded);
    const auto submitted = padded.Submit();
    REQUIRE(cuMemsetD2D8(submitted.address, 32, 21, 24, 4) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
    ImageSourceBinding source{
      .read = std::make_shared<DmaImageRead>(
          pool, padded.PublishAndRead({.original = true, .visible = true, .valid_payload = true}),
          submitted.address),
      .view = request.view,
      .convert = unexpected_conversion};
    REQUIRE(source.valid());
    CHECK_FALSE(source.sampleable());
  }
  std::stop_source display;
  auto verification =
      std::make_shared<CaptureQualification>(CaptureGraphics{"display", display.get_token()});
  const CaptureProduct product_identity{1, 3, 7, 2, 99};
  SECTION("Unmatched or lost physical reads cannot confirm a run") {
    auto selected = verification->select(pool, product_identity);
    REQUIRE(selected);
    CHECK_FALSE(verification->select(pool, product_identity));
    SECTION("Failed commit") {
      selected->committed({1, 3, 8, 2, 99});
      selected->released(99, true);
    }
    SECTION("Missing commit") {
      selected->released(99, true);
    }
    SECTION("Wrong revision") {
      selected->committed(product_identity);
      selected->released(98, true);
    }
    SECTION("Revoked") {
      selected->committed(product_identity);
      selected->released(99, false);
    }
    SECTION("Abandoned") {
      selected->committed(product_identity);
      selected.reset();
    }
    SECTION("Physical release pending at deadline") {
      selected->committed(product_identity);
    }
    SECTION("Replaced candidate") {
      selected.reset();
      selected = verification->select(pool, {1, 3, 9, 2, 100});
      REQUIRE(selected);
      selected->committed({1, 3, 9, 2, 100});
      selected->released(100, true);
      verification->retire(2, true);
      verification->finish(true);
      CHECK_THROWS(verification->await_stop({}, 0ms));
      return;
    }
    verification->retire(1, true);
    verification->finish(true);
    CHECK_THROWS(verification->await_stop({}, 0ms));
    if (selected)
      selected->released(99, true);
    CHECK_THROWS(verification->result("display"));
  }
  SECTION("Initialized source preserves each display and release treatment") {
    enum class Draw {
      Clean,
      Exclusive,
      Shared,
      Recovered,
      Refused
    };
    const auto draw =
        GENERATE(Draw::Clean, Draw::Exclusive, Draw::Shared, Draw::Recovered, Draw::Refused);
    static std::atomic_bool reject_in_place{};
    reject_in_place = draw == Draw::Recovered || draw == Draw::Refused;
    auto writer = pool->Reserve(request);
    REQUIRE(writer);
    const auto access = writer.Submit();
    REQUIRE(cuMemsetD8(access.address, 21, 4096) == CUDA_SUCCESS);
    REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
    auto reader = std::make_shared<DmaImageRead>(
        pool,
        writer.PublishAndRead(
            {.original = true, .visible = true, .valid_payload = true, .initialized_bytes = 128}),
        access.address);
    const auto ticket = reader->lease.grant().ticket;
    const auto crop = request.view.crop({2, 1, 4, 3}, request.key.useful_bytes);
    REQUIRE(crop);
    {
      const ImageSourceBinding source{
        .read = reader, .view = *crop, .convert = unexpected_conversion};
      ImageSourceBinding::SamplingRange range{};
      REQUIRE(source.sampleable(&range));
      CHECK((range.crop == ImageRegion{2, 1, 4, 3}));
      CHECK(range.bytes == 2 * 32 + 4 * 3);
    }
    ImageStream stream(context);
    ImageProductPool products(context, ImageProductLayout::CleanAndSemantic, 2);
    const auto blank = [&](std::uint64_t revision) {
      auto next = products.Acquire();
      products.PublishRetained(stream, next, 4, 3, revision, [&](auto pixels, auto layer, auto) {
        stream.ClearPlane(pixels);
        stream.ClearPlane(layer);
      });
      return products.Commit(std::move(next));
    };
    if (draw == Draw::Refused) {
      auto initial = blank(97);
      const auto clear = [](auto, auto, ImagePlaneView target, auto&, std::uintptr_t handle) {
        REQUIRE(cuMemsetD2D8Async(target.data, target.descriptor.pitch_bytes, 0,
                                  target.descriptor.row_bytes(), target.descriptor.height,
                                  reinterpret_cast<CUstream>(handle)) == CUDA_SUCCESS);
      };
      static_cast<void>(products.PrepareDisplay(stream, 97, workspace, clear));
      REQUIRE(products.SettleWorkspaces().completion_reached);
      REQUIRE(products.PrepareDisplay(stream, 97, workspace, clear));
      REQUIRE(blank(98).revision() == 98);
    }
    auto candidate = products.Acquire();
    CHECK_THROWS_AS(candidate.BindSource({.read = reader, .view = *crop}), std::invalid_argument);
    auto selected = verification->select(pool, product_identity);
    REQUIRE(selected);
    candidate.BindSource(
        {.read = reader,
         .view = *crop,
         .convert = unexpected_conversion,
         .compose =
             [](ImagePlaneView clean, ImagePlaneView, ImagePlaneView target,
                std::uintptr_t handle) {
               if (clean.descriptor.format != ImageFormat::Bgr8 ||
                   target.descriptor.format !=
                       (clean.data == target.data ? ImageFormat::Bgr8 : ImageFormat::Rgba8))
                 throw std::runtime_error("wrong clean or edited color format");
               if (cuMemsetD2D8Async(target.data, target.descriptor.pitch_bytes, 83U,
                                     target.descriptor.row_bytes(), target.descriptor.height,
                                     reinterpret_cast<CUstream>(handle)) != CUDA_SUCCESS)
                 throw std::runtime_error("failed to submit workspace paint");
               if (clean.data == target.data && reject_in_place.exchange(false))
                 throw std::length_error("reject submitted edit after paint");
             },
         .qualification = selected});
    std::uint64_t released{};
    candidate.ObserveRelease(std::make_shared<ImageReadObserver::element_type>(
        [&](ImageReadReceipt receipt) { released = receipt.revision; }));
    ImagePlaneView semantic;
    products.PublishRetained(
        stream, candidate, 4, 3, 99,
        [&](ImagePlaneView clean, ImagePlaneView layer, std::uintptr_t handle) {
          CHECK(clean.data == access.address + crop->offset);
          semantic = layer;
          REQUIRE(cuMemsetD2D8Async(layer.data, layer.descriptor.pitch_bytes, 0,
                                    layer.descriptor.row_bytes(), layer.descriptor.height,
                                    reinterpret_cast<CUstream>(handle)) == CUDA_SUCCESS);
        });
    if (draw == Draw::Clean)
      candidate.RememberTransparentSemantic(semantic);
    if (draw != Draw::Shared)
      reader.reset();
    if (draw == Draw::Refused) {
      products.FinalizeWorkspace(candidate, {});
      const auto done = products.SettleWorkspaces();
      REQUIRE(done.completion_reached);
      REQUIRE_FALSE(done.failure);
      REQUIRE_FALSE(reject_in_place.load());
      REQUIRE(candidate.refusal());
      CHECK_THROWS_AS(products.Commit(std::move(candidate)), std::length_error);
      CHECK(products.SelectedFacts().revision == 98);
      candidate = {};
      REQUIRE(blank(100).revision() == 100);
      CHECK(products.SelectedFacts().revision == 100);
      return;
    }
    auto product = products.Commit(std::move(candidate));
    selected->committed(product_identity);
    const auto legacy = [](auto, auto, auto, auto, auto) {
      FAIL("unexpected legacy finalization");
    };
    if (!products.PrepareDisplay(stream, product.revision(), workspace, legacy)) {
      const auto settled = products.SettleWorkspaces();
      REQUIRE(settled.completion_reached);
      REQUIRE_FALSE(settled.failure);
      REQUIRE(products.PrepareDisplay(stream, product.revision(), workspace, legacy));
    }
    CHECK((products.StorageFootprint().preimage_reserved_bytes != 0) == (draw == Draw::Exclusive));
    context.Bind();
    auto first = [](CUdeviceptr address) {
      std::uint8_t pixel{};
      REQUIRE(cuMemcpyDtoH(&pixel, address, 1) == CUDA_SUCCESS);
      return pixel;
    };
    auto clean = product.Borrow();
    REQUIRE(clean.valid());
    REQUIRE(clean.plane(0).source());
    CHECK(first(clean.plane(0).plane().data) == 21);
    CHECK(bool(clean.plane(0).source()->preimage) == (draw == Draw::Exclusive));
    if (draw == Draw::Exclusive) {
      CHECK(clean.plane(0).source()->preimage->original.ticket == ticket);
      CHECK_FALSE(pool->Acquire(ticket));
      auto latest = pool->Latest();
      REQUIRE(latest);
      CHECK(latest.grant().provenance == ticket);
      auto access_read = latest.Submit();
      CHECK(first(access_read.address) == 21);
      CHECK(first(access_read.address + 3 * 24 + 7 * 3) == 21);
      CHECK(first(access_read.address + 24 + 6) == 21);
      latest.Complete({.original = true, .visible = true, .valid_payload = true});
    } else
      CHECK(pool->Acquire(ticket));
    auto sampled = workspace->SampledSource();
    if (draw == Draw::Shared || draw == Draw::Recovered) {
      CHECK_FALSE(reject_in_place.load());
      CHECK(products.SelectedFacts().revision == 99);
      CHECK_FALSE(sampled.typed());
      CHECK(first(workspace->plane(4, 3).data) == 83);
      CHECK(first(access.address + crop->offset) == 21);
    } else {
      REQUIRE(sampled.valid());
      CHECK(sampled.clean().data == access.address + crop->offset);
      CHECK(first(sampled.clean().data) == (draw == Draw::Exclusive ? 83 : 21));
      if (draw == Draw::Exclusive)
        CHECK_FALSE(pool->Acquire(sampled.read->lease.grant().ticket));
    }
    WorkspaceAccessPeer peer(workspace);
    REQUIRE(peer.Acquire(peer.Access(), product.revision()));
    CHECK_FALSE(workspace->ReserveWrite());
    CHECK(released == 0);
    if (draw == Draw::Exclusive) {
      clean = {};
      auto next = products.Acquire();
      products.PublishRetained(stream, next, 4, 3, 100, [&](auto pixels, auto layer, auto) {
        stream.ClearPlane(pixels);
        stream.ClearPlane(layer);
      });
      auto replacement = products.Commit(std::move(next));
      CHECK(replacement.revision() == 100);
      CHECK(first(access.address + crop->offset) == 83);
    }
    const bool stop_first = draw == Draw::Clean || draw == Draw::Shared;
    auto settle = [&] {
      verification->retire(1, true);
      verification->finish(true);
    };
    if (stop_first)
      settle();
    auto waiting = test::launch_async([&] { verification->await_stop({}, 5s); });
    workspace->CompleteRead(product.revision(), 1, 1);
    if (!stop_first)
      settle();
    REQUIRE_NOTHROW(waiting.get());
    CHECK_THROWS(verification->result("display"));
    CHECK(released == product.revision());
    if (draw == Draw::Exclusive) {
      CHECK(first(access.address + crop->offset) == 83);
      auto independent = pool->AcquireDisplay(sampled.read->lease.grant().ticket);
      REQUIRE(independent);
      sampled = {};
      CHECK(products.SelectedFacts().revision == 100);
      CHECK(first(access.address + crop->offset) == 83);
      independent = {};
      test_support::wait_for_restored_slot(*pool, ticket);
      CHECK(first(access.address + crop->offset) == 21);
      auto restored = pool->Latest();
      REQUIRE(restored);
      CHECK(restored.grant().ticket.slot == ticket.slot);
      CHECK(restored.grant().ticket.generation != ticket.generation);
    }
  }
}

TEST_CASE("Late workspace admission preserves raw storage then aliases the next clean publication",
          "[gpu][workspace][hardware]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  const int source_device = GENERATE(0, 1);
  if (source_device >= test::checked_cuda_device_count())
    SKIP("second CUDA device unavailable");
  CAPTURE(source_device);
  REQUIRE(cuInit(0U) == CUDA_SUCCESS);
  auto allocation = std::make_unique<test_support::VulkanWorkspaceFixture>(source_device, 4U, 3U);
  auto layout = allocation->layout();
  std::size_t finalizations = 0U;
  bool fail_finalization = false;
  SystemImageRuntimeConfig config{.device = source_device,
                                  .context_mode = DeviceContextMode::PrimaryInterop};
  config.workspace_finalize = [&](ImagePlaneView clean, ImagePlaneView, ImagePlaneView destination,
                                  ImageWorkspaceCoverage coverage, std::uintptr_t stream) {
    CHECK(coverage.full_image);
    ++finalizations;
    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = clean.data;
    copy.srcPitch = clean.descriptor.pitch_bytes;
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = destination.data;
    copy.dstPitch = destination.descriptor.pitch_bytes;
    copy.WidthInBytes = clean.descriptor.row_bytes();
    copy.Height = clean.descriptor.height;
    REQUIRE(cuMemcpy2DAsync(&copy, reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
    if (fail_finalization)
      throw std::runtime_error("injected finalization failure after submission");
  };
  SystemImageRuntime runtime(std::move(config));
  DeviceContext display(source_device, cuda_image_copy_backend());
  const auto fill = [](ImagePlaneView clean, ImagePlaneView, std::uintptr_t stream) {
    REQUIRE(cuMemsetD2D8Async(clean.data, clean.descriptor.pitch_bytes, 37U,
                              clean.descriptor.row_bytes(), clean.descriptor.height,
                              reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
  };
  runtime.Publish(4U, 3U, fill);
  auto completed = runtime.Completed();
  const auto raw = runtime.Borrow().plane(0U).plane().data;
  auto workspace = ImageWorkspace::Create(display, layout);
  CHECK_THROWS_AS(workspace->Admit(workspace->identity(), layout.device_incarnation + 1U),
                  std::invalid_argument);
  auto descriptor = allocation->Export();
  REQUIRE(descriptor.get() >= 0);
  mmltk::common::io::ScopedFd transferred(descriptor.release());
  CHECK(descriptor.get() == -1);
  REQUIRE(workspace->QueueAllocation(std::move(transferred)));
  workspace->Admit(workspace->identity(), layout.device_incarnation);
  allocation.reset();  // Native backing remains valid after all Vulkan owners retire.
  const auto check_pixels = [](ImagePlaneView plane, DeviceContext context,
                               std::byte expected = std::byte{37U}) {
    context.Bind();
    std::vector<std::byte> pixels(plane.descriptor.row_bytes() * plane.descriptor.height);
    test_support::read_plane(plane, std::as_writable_bytes(std::span(pixels)));
    CHECK(std::ranges::all_of(pixels, [expected](auto byte) { return byte == expected; }));
  };
  check_pixels(workspace->plane(layout.width, layout.height), display, std::byte{});
  const auto prepare = [&](const std::shared_ptr<ImageWorkspace>& target) {
    if (!runtime.PrepareDisplay(runtime.OutputFacts().revision, target)) {
      const auto settled = target->Settle();
      REQUIRE(settled.completion_reached);
      REQUIRE_FALSE(settled.failure);
    }
    REQUIRE(runtime.PrepareDisplay(runtime.OutputFacts().revision, target));
  };
  prepare(workspace);
  CHECK(runtime.Borrow().plane(0U).plane().data == raw);
  CHECK(runtime.BorrowWorkspace().plane().data != raw);
  CHECK(finalizations == 1U);
  check_pixels(runtime.BorrowWorkspace().plane(), display);
  completed = {};
  runtime.Publish(4U, 3U, fill);
  prepare(workspace);
  CHECK(runtime.Borrow().plane(0U).plane().allocation.identity == workspace->identity());
  CHECK(finalizations == 1U);
  check_pixels(runtime.Borrow().plane(0U).plane(), runtime.Borrow().plane(0U).context());
  auto borrowed = runtime.BorrowWorkspace();
  REQUIRE(borrowed.valid());
  CHECK(borrowed.layout().offset_bytes == layout.offset_bytes);
  auto completion = std::move(borrowed).TakeCompletion();
  SystemImageRuntime::CompletedOutput baseline;
  CHECK_FALSE(runtime.TryAcquireOutput(baseline).valid());
  completion->Complete();
  CHECK(runtime.TryAcquireOutput(baseline).valid());
  completion.reset();
  borrowed = {};
  runtime.Publish(8U, 3U, fill);
  CHECK_FALSE(runtime.BorrowWorkspace().valid());
  const auto grown_raw = runtime.Borrow().plane(0U).plane().data;
  const auto grown_revision = runtime.OutputFacts().revision;
  allocation = std::make_unique<test_support::VulkanWorkspaceFixture>(source_device, 8U, 3U);
  layout = allocation->layout();
  auto wrong_device = layout;
  wrong_device.device_uuid[0U] ^= 1U;
  auto rejected = ImageWorkspace::Create(display, wrong_device);
  REQUIRE(rejected->QueueAllocation(allocation->Export()));
  CHECK_THROWS(rejected->Admit(rejected->identity(), wrong_device.device_incarnation));
  rejected.reset();
  auto replacement = ImageWorkspace::Create(display, layout);
  CHECK(replacement->identity() != workspace->identity());
  REQUIRE(replacement->QueueAllocation(allocation->Export()));
  replacement->Admit(replacement->identity(), layout.device_incarnation);
  fail_finalization = true;
  CHECK_THROWS(runtime.PrepareDisplay(runtime.Completed().revision(), replacement));
  CHECK_FALSE(runtime.BorrowWorkspace().valid());
  CHECK(runtime.OutputFacts().revision == grown_revision);
  CHECK(runtime.Borrow().plane(0U).plane().data == grown_raw);
  fail_finalization = false;
  prepare(replacement);
  CHECK(runtime.BorrowWorkspace().revision() == grown_revision);
  CHECK(runtime.Borrow().plane(0U).plane().data == grown_raw);
  CHECK(finalizations == 3U);
  if (test::checked_cuda_device_count() > 1) {
    test_support::VulkanWorkspaceFixture remote_allocation(1 - source_device, 8U, 3U);
    const auto remote_layout = remote_allocation.layout();
    auto remote = ImageWorkspace::Create(
        DeviceContext(1 - source_device, cuda_image_copy_backend()), remote_layout);
    REQUIRE(remote->QueueAllocation(remote_allocation.Export()));
    remote->Admit(remote->identity(), remote_layout.device_incarnation);
    prepare(remote);
    CHECK(runtime.BorrowWorkspace().layout().device == 1 - source_device);
    CHECK(runtime.Borrow().plane(0U).plane().data == grown_raw);
    CHECK(finalizations == 3U);
    CHECK(remote->StorageFootprint().device_bytes == remote->allocation_bytes());
  }
}

TEST_CASE("Display damage transfers preserve complete pixels in both physical device directions",
          "[gpu][workspace][hardware][copy]") {
  if (test::checked_cuda_device_count() < 2)
    SKIP("two CUDA devices required for display transfer");
  const int source_device = GENERATE(0, 1);
  const bool semantic = GENERATE(false, true);
  const int display_device = 1 - source_device;
  auto backend = cuda_image_copy_backend();
  CAPTURE(source_device, display_device, semantic);
  INFO("peer route available: " << backend->CanAccessPeer(display_device, source_device));
  DeviceContext producer(source_device, backend), display(display_device, backend);
  ImageStream stream(producer);
  ImageProductBuffer product(
      producer, semantic ? ImageProductLayout::CleanAndSemantic : ImageProductLayout::Clean);
  test_support::VulkanWorkspaceFixture allocation(display_device, 4U, 3U);
  auto workspace = ImageWorkspace::Create(display, allocation.layout());
  REQUIRE(workspace->QueueAllocation(allocation.Export()));
  workspace->Admit(workspace->identity(), workspace->layout().device_incarnation);
  const auto finalize = [](ImagePlaneView clean, ImagePlaneView overlay, ImagePlaneView target,
                           ImageWorkspaceCoverage coverage, std::uintptr_t execution) {
    const auto input = overlay.valid() ? overlay : clean;
    const auto copy_region = [&](ImageWorkspaceRegion region) {
      CUDA_MEMCPY2D copy{};
      copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
      copy.srcDevice = input.data;
      copy.srcPitch = input.descriptor.pitch_bytes;
      copy.srcXInBytes = static_cast<std::size_t>(region.x1) * 4U;
      copy.srcY = static_cast<std::size_t>(region.y1);
      copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
      copy.dstDevice = target.data;
      copy.dstPitch = target.descriptor.pitch_bytes;
      copy.dstXInBytes = copy.srcXInBytes;
      copy.dstY = copy.srcY;
      copy.WidthInBytes = static_cast<std::size_t>(region.x2 - region.x1) * 4U;
      copy.Height = static_cast<std::size_t>(region.y2 - region.y1);
      REQUIRE(cuMemcpy2DAsync(&copy, reinterpret_cast<CUstream>(execution)) == CUDA_SUCCESS);
    };
    if (coverage.full_image)
      copy_region({0, 0, 4, 3});
    else
      for (const auto region : coverage.regions)
        copy_region(region);
  };
  const auto publish = [&](bool changed) {
    producer.Bind();
    product.Publish(stream, 4U, 3U, [&](auto clean, auto overlay, auto execution) {
      for (const auto& plane : {clean, overlay}) {
        if (!plane.valid())
          continue;
        const unsigned char base = plane.descriptor.kind == ImagePlaneKind::Clean ? 37U : 91U;
        REQUIRE(cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes, base, 16U, 3U,
                                  reinterpret_cast<CUstream>(execution)) == CUDA_SUCCESS);
        if (changed)
          REQUIRE(cuMemsetD2D8Async(plane.data + plane.descriptor.pitch_bytes + 4U,
                                    plane.descriptor.pitch_bytes, 173U, 8U, 1U,
                                    reinterpret_cast<CUstream>(execution)) == CUDA_SUCCESS);
      }
    });
  };
  const auto check = [&](bool changed) {
    const auto settled = workspace->Settle();
    REQUIRE(settled.completion_reached);
    REQUIRE_FALSE(settled.failure);
    REQUIRE(workspace->revision() == product.revision());
    display.Bind();
    std::array<std::uint8_t, 48U> bytes{};
    const auto plane = workspace->plane(4U, 3U);
    test_support::read_plane(plane, std::as_writable_bytes(std::span(bytes)));
    for (std::size_t index = 0U; index != bytes.size(); ++index)
      CHECK(bytes[index] == (changed && index >= 20U && index < 28U ? 173U : semantic ? 91U : 37U));
  };
  publish(false);
  workspace->Finalize(product.Borrow(), {}, finalize);
  check(false);
  const auto baseline = workspace->Content();
  publish(true);
  const std::array<ImageWorkspaceRegion, 1U> region{{{1, 1, 3, 2}}};
  workspace->Finalize(product.Borrow(), {workspace->identity(), region, false, baseline}, finalize);
  check(true);
}

TEST_CASE(
    "Asynchronous workspace finalization retains raw custody until the owner settles its "
    "notification",
    tags) {
  auto [backend, runtime] = PublishedWorkspaceImage{};
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout(0));
  const auto raw = runtime.ObserveWorkspace();
  const bool settle_directly = GENERATE(false, true);
  const bool throwing_sinks = GENERATE(false, true);

  struct DisplayObservation {
    std::size_t notifications = 0U;
    bool ready = false;
  };

  const auto display = std::make_shared<DisplayObservation>();
  workspace->SetDisplayAvailabilitySink(std::make_shared<const std::function<void()>>(
      [display, throwing_sinks, weak = std::weak_ptr{workspace},
       content = ImageWorkspaceContent{raw.product_owner, raw.product_revision}] {
        ++display->notifications;
        const auto completed = weak.lock();
        display->ready = completed && completed->Contains(content) && completed->WriteAvailable();
        if (throwing_sinks)
          throw std::runtime_error("display wake failure");
      }));
  backend->defer_notifications = true;
  CHECK_FALSE(runtime.PrepareDisplay(raw.product_revision, workspace));
  const auto product_wakes = std::make_shared<std::size_t>(0U);
  if (throwing_sinks) {
    ImageWorkspaceTestAccess::SetAvailabilitySink(
        *workspace, std::make_shared<const std::function<void()>>([product_wakes] {
          ++*product_wakes;
          throw std::runtime_error("product wake failure");
        }));
  } else {
    ImageWorkspaceTestAccess::SetAvailabilitySink(*workspace, {});
  }
  workspace->CancelWrite();
  CHECK(*product_wakes == 0U);
  CHECK_FALSE(workspace->Contains({raw.product_owner, raw.product_revision}));
  CHECK_FALSE(runtime.DetachDisplay(workspace));
  auto baseline = runtime.Completed();
  CHECK_FALSE(runtime.TryAcquireOutput(baseline).valid());
  CHECK(runtime.Borrow().valid());
  CHECK_FALSE(workspace->ReserveDisplayWrite());
  CHECK_NOTHROW(backend->CompleteNotifications());
  CHECK(*product_wakes == (throwing_sinks ? 1U : 0U));
  CHECK_FALSE(workspace->Contains({raw.product_owner, raw.product_revision}));
  CHECK(display->notifications == 0U);
  CHECK(backend->planes_freed == 0U);
  if (settle_directly) {
    const auto settled = workspace->Settle();
    REQUIRE(settled.completion_reached);
    REQUIRE_FALSE(settled.failure);
  } else {
    runtime.CompleteWorkspaces();
  }
  REQUIRE(workspace->Contains({raw.product_owner, raw.product_revision}));
  CHECK(display->notifications == 1U);
  CHECK(display->ready);
  runtime.CompleteWorkspaces();
  CHECK(display->notifications == 1U);
  REQUIRE(workspace->ReserveDisplayWrite());
  workspace->CancelDisplayWrite();
  workspace->SetDisplayAvailabilitySink({});
  ImageWorkspaceTestAccess::SetAvailabilitySink(*workspace, {});
  CHECK(*reinterpret_cast<const std::byte*>(runtime.BorrowWorkspace().plane().data) ==
        std::byte{37});
  CHECK(runtime.TryAcquireOutput(baseline).valid());
  CHECK(runtime.PrepareDisplay(raw.product_revision, workspace));
}

TEST_CASE("Cross-device display detachment preserves pending finalization settlement",
          "[gpu][workspace][display]") {
  auto [backend, runtime] = PublishedWorkspaceImage{};
  auto workspace =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout(1));
  backend->defer_notifications = true;
  CHECK_FALSE(runtime.PrepareDisplay(runtime.Completed().revision(), workspace));
  REQUIRE(workspace->ObserveAccess().completion_pending);
  auto baseline = runtime.Completed();
  CHECK_FALSE(runtime.TryAcquireOutput(baseline).valid());
  CHECK_FALSE(runtime.DetachDisplay(workspace));
  auto replacement =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout(1));
  CHECK_FALSE(runtime.PrepareDisplay(baseline.revision(), replacement));
  backend->CompleteNotifications();
  runtime.CompleteWorkspaces();
  CHECK_FALSE(workspace->ObserveAccess().completion_pending);
  CHECK(workspace->WriteAvailable());
  REQUIRE(runtime.DetachDisplay(workspace));
  CHECK(runtime.TryAcquireOutput(baseline).valid());
  REQUIRE(workspace->ReserveDisplayWrite());
  workspace->CancelDisplayWrite();
}

TEST_CASE("Workspace cancellation publishes availability before ordered product and display wakes",
          tags) {
  auto backend = test_support::ResetImageBackend();
  auto workspace =
      ImageWorkspaceTestAccess::CreateAdmitted(backend, ImageWorkspaceTestAccess::Layout(0));
  const bool throwing_sinks = GENERATE(false, true);

  struct Observation {
    bool display;
    bool available;
  };

  auto observed = std::make_shared<std::vector<Observation>>();
  const auto make_sink = [&](bool display) {
    return std::make_shared<const std::function<void()>>(
        [observed, weak = std::weak_ptr{workspace}, throwing_sinks, display] {
          const auto owner = weak.lock();
          if (!owner)
            return;
          // This takes the access lock: callbacks must run outside it.
          static_cast<void>(owner->StorageFootprint());
          observed->push_back({display, owner->WriteAvailable()});
          if (throwing_sinks)
            throw std::runtime_error("availability wake failure");
        });
  };
  ImageWorkspaceTestAccess::SetAvailabilitySink(*workspace, make_sink(false));
  workspace->SetDisplayAvailabilitySink(make_sink(true));
  REQUIRE(workspace->ReserveDisplayWrite());
  CHECK_NOTHROW(workspace->CancelDisplayWrite());
  REQUIRE(observed->size() == 3U);
  CHECK_FALSE((*observed)[0].display);
  CHECK_FALSE((*observed)[0].available);
  CHECK_FALSE((*observed)[1].display);
  CHECK((*observed)[1].available);
  CHECK((*observed)[2].display);
  CHECK((*observed)[2].available);
  observed->clear();
  REQUIRE(workspace->ReserveWrite());
  CHECK_NOTHROW(workspace->CancelWrite());
  REQUIRE(observed->size() == 2U);
  CHECK_FALSE((*observed)[0].display);
  CHECK((*observed)[0].available);
  CHECK((*observed)[1].display);
  CHECK((*observed)[1].available);
  observed->clear();
  REQUIRE(workspace->ReserveDisplayWrite());
  CHECK_NOTHROW(workspace->Detach(0U));
  REQUIRE(observed->size() == 1U);
  CHECK((*observed)[0].display);
  CHECK_FALSE((*observed)[0].available);
  ImageWorkspaceTestAccess::SetAvailabilitySink(*workspace, {});
  workspace->SetDisplayAvailabilitySink({});
  CHECK_NOTHROW(workspace->CancelDisplayWrite());
  CHECK(workspace->WriteAvailable());
  REQUIRE(workspace->ReserveWrite());
  CHECK_NOTHROW(workspace->CancelWrite());
  CHECK(workspace->WriteAvailable());
  CHECK_NOTHROW(workspace->Detach(0U));
}

TEST_CASE("Shutdown settles pending workspace finalization with allocation-local cleanup custody",
          tags) {
  // CLEANUP-IGNORE: Workspace admission already uses its shared factory; each test owns its separate retirement observation.
  auto backend = test_support::ResetImageBackend();
  // CLEANUP-IGNORE: Workspace creation already uses the shared admission factory; each test retains its own retirement observation for distinct lifetime checks.
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout(0));
  auto observation = workspace->ObserveRetirement();
  {
    SystemImageRuntime runtime(test_support::WorkspaceRuntimeConfig(backend));
    runtime.Publish(4U, 3U, [](auto, auto, auto) {});
    backend->defer_notifications = true;
    CHECK_FALSE(runtime.PrepareDisplay(runtime.OutputFacts().revision, workspace));
    REQUIRE(observation.TransferToProducer());
    workspace.reset();
    const auto retired = runtime.Retire();
    CHECK(retired.safe_to_destroy);
    CHECK_FALSE(retired.failure);
  }
  CHECK(observation.TakeResult().complete);
  CHECK_FALSE(observation.TakeResult().claimed);
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
}

TEST_CASE("Stream notifications retain independent terminal status across moves and reuse", tags) {
  auto backend = std::make_shared<FakeImageBackend>();
  backend->defer_notifications = true;
  {
    DeviceContext context(0, backend);
    ImageStream first(context), second(context);
    std::atomic_uint first_wakes{0U}, second_wakes{0U};
    first.Notify([&] { ++first_wakes; });
    second.Notify([&] { ++second_wakes; });
    const auto first_handle = first.native_handle();
    ImageStream moved(std::move(first));
    backend->CompleteNotifications(first_handle);
    CHECK(first_wakes == 1U);
    CHECK(second_wakes == 0U);
    CHECK(moved.Settle().completion_reached);
    CHECK(second_wakes == 0U);
    moved.Notify([&] { ++first_wakes; });
    backend->CompleteNotifications(first_handle, CUDA_ERROR_LAUNCH_FAILED);
    const auto failed = moved.Settle();
    CHECK(failed.completion_reached);
    CHECK(is_image_execution_failure(failed.failure));
    CHECK(first_wakes == 2U);
    CHECK(second_wakes == 0U);
    // Replacement settles the destination's pending callback before moving
    // the source's terminal status and its retained stream custody.
    second = std::move(moved);
    CHECK(second_wakes == 1U);
    CHECK(second.Settle().failure == failed.failure);
  }
  CHECK(backend->contexts_created == backend->contexts_destroyed);
  CHECK(backend->streams_destroyed == 2U);
}

TEST_CASE("Stream notification registration failure releases only unregistered callback storage",
          tags) {
  auto backend = std::make_shared<FakeImageBackend>();
  const auto rejected =
      std::make_exception_ptr(std::runtime_error("notification registration rejected"));
  {
    DeviceContext context(0, backend);
    ImageStream stream(context);
    auto closure = std::make_shared<int>(7);
    std::weak_ptr<int> observed = closure;
    backend->FailAfter(FakeImageBackend::FailurePoint::NotifyStream, 0U, rejected);
    try {
      stream.Notify([retained = std::move(closure)] {});
      FAIL("notification registration must report its failure");
    } catch (...) {
      CHECK(std::current_exception() == rejected);
    }
    CHECK(observed.expired());
    unsigned wakes = 0U;
    stream.Notify([&] { ++wakes; });
    CHECK(stream.Settle().completion_reached);
    CHECK(wakes == 1U);
  }
  CHECK(backend->contexts_created == backend->contexts_destroyed);
}

TEST_CASE("Owner completion retains notification captures until the wake callback returns", tags) {
  auto backend = std::make_shared<FakeImageBackend>();
  backend->defer_notifications = true;
  SystemImageRuntime runtime({.device = 0, .backend = backend});
  test::TestGate callback_return("notification wake callback return");
  auto captured = std::make_shared<int>(19);
  std::weak_ptr<int> retained = captured;
  auto admitted = backend->ObserveNextNotificationStream();
  runtime.NotifyWorkCompletion(
      [capture = std::move(captured), gate = callback_return.receipt()] { gate.ArriveAndWait(); });
  const auto stream = test::await_test_future(admitted, "notification capture admitted");
  auto callback = test::launch_async([&] { backend->CompleteNotifications(stream); });
  std::future<void> completed;
  auto cleanup = test::ScopedTestCleanup{[&] {
    callback_return.Release();
    if (callback.valid())
      callback.wait();
    if (completed.valid())
      completed.wait();
  }};
  REQUIRE(callback_return.WaitEntered(2s));
  completed = test::launch_async([&] { runtime.CompleteWork(); });
  CHECK_FALSE(retained.expired());
  MMLTK_EXPECT_PENDING(CHECK, completed);
  callback_return.Release();
  test::await_test_future(callback, "notification callback returned");
  test::await_test_future(completed, "owner completion after callback return");
  CHECK(retained.expired());
}

auto prepare_delayed_workspace(SystemImageRuntime& runtime,
                               const std::shared_ptr<FakeImageBackend>& backend) {
  auto workspace = test_support::ImageWorkspaceTestAccess::CreateAdmitted(
      backend, test_support::ImageWorkspaceTestAccess::Layout(0));
  backend->defer_notifications = true;
  auto admitted = backend->ObserveNextNotificationStream();
  CHECK_FALSE(runtime.PrepareDisplay(runtime.OutputFacts().revision, workspace));
  const auto stream = test::await_test_future(admitted, "display notification admitted");
  return std::pair{std::move(workspace), stream};
}

TEST_CASE("Output admission drains its completed workspace read without another render cycle",
          tags) {
  auto backend = test_support::ResetImageBackend();
  SystemImageRuntime runtime({.device = 0,
                              .backend = backend,
                              .workspace_finalize = test_support::FakeWorkspaceFinalizer(backend)});
  runtime.Publish(4U, 3U, FillFakePlanes{.clean = 83});
  auto [workspace, stream] = prepare_delayed_workspace(runtime, backend);
  auto baseline = runtime.Completed();
  REQUIRE_FALSE(runtime.TryAcquireOutput(baseline).valid());
  std::stop_source stop;
  std::promise<void> entered;
  std::future<SystemImageRuntime::OutputCandidate> acquired;
  auto cleanup = test::ScopedTestCleanup{[&] {
    stop.request_stop();
    backend->CompleteNotifications(stream);
    if (acquired.valid())
      acquired.wait();
  }};
  SECTION("Notification precedes the admission epoch") {
    backend->CompleteNotifications(stream);
    auto candidate = runtime.AcquireOutput(stop.get_token(), std::move(baseline));
    REQUIRE(candidate.valid());
    CHECK(workspace->revision() != 0U);
  }
  SECTION("Notification races the admission check and wait") {
    acquired = test::launch_async([&] {
      entered.set_value();
      return runtime.AcquireOutput(stop.get_token(), std::move(baseline));
    });
    test::await_test_promise(entered, "output acquisition entered");
    backend->CompleteNotifications(stream);
    auto candidate =
        test::await_test_future(acquired, "output acquisition after display completion");
    REQUIRE(candidate.valid());
    CHECK(workspace->revision() != 0U);
  }
  SECTION("An admission drain retains custody until physical settlement") {
    backend->CompleteNotifications(stream);
    auto settlement =
        backend->HoldStreamSettlements("output admission physical display settlement");
    acquired = test::launch_async(
        [&] { return runtime.AcquireOutput(stop.get_token(), std::move(baseline)); });
    test::AwaitedTestGate release(*settlement, 2s);
    MMLTK_EXPECT_PENDING(CHECK, acquired);
    CHECK(backend->planes_freed == 0U);
    settlement->Release();
    REQUIRE(test::await_test_future(acquired, "output admission physical completion").valid());
  }
  SECTION("A source quarantined during copy admission leaves the selected receiver intact") {
    SystemImageRuntime source{{.device = 0, .backend = backend}};
    source.Publish(4U, 3U, FillFakePlanes{.clean = 19});
    auto reader = source.Borrow();
    REQUIRE(reader.valid());
    const auto selected = baseline.revision();
    baseline = {};
    backend->CompleteNotifications(stream);
    auto settlement =
        backend->HoldStreamSettlements("receiver display settlement during copy admission", stream);
    auto copy = test::launch_async([&] { return runtime.CopyFrom(source.Borrow()); });
    test::AwaitedTestGate release(*settlement, 2s);
    reader.Quarantine();
    settlement->Release();
    MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS_WITH, copy, "quarantined copy refusal", 2s,
                                "source image product lacks a receiver plane");
    CHECK(runtime.OutputFacts().revision == selected);
    const auto retained = runtime.Borrow();
    REQUIRE(retained.valid());
    CHECK(retained.plane(0U).revision() == selected);
    CHECK(*reinterpret_cast<const std::uint8_t*>(retained.plane(0U).plane().data) == 83U);
  }
  SECTION("Stop wakes admission with the workspace read still pending") {
    acquired = test::launch_async([&] {
      entered.set_value();
      return runtime.AcquireOutput(stop.get_token(), std::move(baseline));
    });
    test::await_test_promise(entered, "stoppable output acquisition entered");
    stop.request_stop();
    CHECK_FALSE(test::await_test_future(acquired, "stopped output acquisition").valid());
    CHECK(workspace->revision() == 0U);
  }
}

TEST_CASE(
    "Workspace terminal notification propagates exact failure while preserving retained raw pixels",
    tags) {
  auto backend = test_support::ResetImageBackend();
  const auto failure = std::make_exception_ptr(std::runtime_error("display execution failed"));
  {
    SystemImageRuntime runtime(
        {.device = 0,
         .backend = backend,
         .workspace_finalize = test_support::FakeWorkspaceFinalizer(backend)});
    runtime.Publish(4U, 3U, FillFakePlanes{.clean = 61});
    auto [workspace, stream] = prepare_delayed_workspace(runtime, backend);
    backend->SetStreamSettlement(stream, {.completion_reached = true, .failure = failure});
    backend->CompleteNotifications(stream, CUDA_ERROR_LAUNCH_FAILED);
    auto baseline = runtime.Completed();
    try {
      static_cast<void>(runtime.AcquireOutput({}, std::move(baseline)));
      FAIL("workspace admission must report terminal execution failure");
    } catch (...) {
      CHECK(test_support::ContainsImageFailure(std::current_exception(), failure));
    }
    CHECK(workspace->revision() == 0U);
    CHECK(*reinterpret_cast<const std::byte*>(runtime.Borrow().plane(0U).plane().data) ==
          std::byte{61});
    CHECK(runtime.DetachDisplay(workspace));
  }
  CHECK(backend->planes_allocated == backend->planes_freed);
  CHECK(backend->contexts_created == backend->contexts_destroyed);
}

TEST_CASE("Workspace damage accumulates skipped raw revisions for each display baseline", tags) {
  ImageWorkspaceDamage damage;
  const std::array<ImageWorkspaceRegion, 2U> first{{{2, 3, 5, 7}, {9, 10, 12, 15}}};
  damage.Record({7U, 1U}, {});
  damage.Record({7U, 3U}, {.regions = first, .full_image = false, .baseline = {7U, 1U}});
  const ImageWorkspaceRegion second{20, 1, 25, 4};
  damage.Record({7U, 8U}, {.regions = {&second, 1U}, .full_image = false, .baseline = {7U, 3U}});
  const auto older = damage.Since({7U, 1U}, {7U, 8U}, 101U);
  REQUIRE_FALSE(older.full_image);
  REQUIRE(older.regions.size() == 3U);
  CHECK(older.allocation_identity == 101U);
  CHECK(older.baseline == ImageWorkspaceContent{7U, 1U});
  CHECK(older.regions[0U] == first[0U]);
  CHECK(older.regions[1U] == first[1U]);
  CHECK(older.regions[2U] == second);
  const auto newer = damage.Since({7U, 3U}, {7U, 8U}, 102U);
  REQUIRE_FALSE(newer.full_image);
  CHECK(newer.regions.front() == second);
  CHECK(damage.Since({9U, 3U}, {7U, 8U}, 102U).full_image);
  CHECK(damage.Since({7U, 2U}, {7U, 8U}, 102U).full_image);
  damage.Record({7U, 9U}, {});
  CHECK(damage.Since({7U, 8U}, {7U, 9U}, 102U).full_image);
  for (std::uint64_t revision = 10U; revision != 100U; ++revision)
    damage.Record({7U, revision},
                  {.regions = {&second, 1U}, .full_image = false, .baseline = {7U, revision - 1U}});
  CHECK(damage.Since({7U, 9U}, {7U, 99U}, 102U).full_image);
  CHECK_FALSE(damage.Since({7U, 98U}, {7U, 99U}, 102U).full_image);
}

TEST_CASE("Workspace damage retains bounded disjoint conservative patches", tags) {
  const bool separate_revisions = GENERATE(false, true);
  std::vector<ImageWorkspaceRegion> input, expected;
  SECTION("distant and contained rectangles") {
    input = {{0, 0, 4, 4}, {10, 10, 12, 12}, {1, 1, 2, 2}};
    expected = {{0, 0, 4, 4}, {10, 10, 12, 12}};
  }
  SECTION("overlap requires rescanning previously disjoint rectangles") {
    input = {{0, 0, 2, 2}, {3, 3, 5, 5}, {1, 4, 4, 6}, {0, 1, 2, 5}};
    expected = {{0, 0, 5, 6}};
  }
  SECTION("matching edges merge without added area") {
    input = {{0, 0, 2, 2}, {2, 0, 4, 2}, {0, 2, 4, 4}};
    expected = {{0, 0, 4, 4}};
  }
  SECTION("partial edges and corners remain separate") {
    input = {{0, 0, 2, 2}, {2, 1, 4, 3}, {4, 3, 6, 5}};
    expected = input;
  }
  SECTION("empty and inverted patches contribute nothing") {
    input = {{0, 0, 0, 1}, {0, 2, 1, 1}, {3, 3, 4, 4}};
    expected = {{3, 3, 4, 4}};
  }
  SECTION("eight distant patches stay sparse") {
    for (int index = 0; index != 8; ++index)
      input.push_back({index * 3, 0, index * 3 + 1, 1});
    expected = input;
  }
  SECTION("overflow stays coarsened for later distant patches") {
    for (int index = 0; index != 10; ++index)
      input.push_back({index * 3, 0, index * 3 + 1, 1});
    expected = {{0, 0, 28, 1}};
  }
  ImageWorkspaceDamage damage;
  ImageWorkspaceContent current{7U, 1U};
  if (separate_revisions) {
    for (const auto region : input) {
      const auto baseline = current;
      ++current.revision;
      damage.Record(current, {.regions = {&region, 1U}, .full_image = false, .baseline = baseline});
    }
  } else {
    ++current.revision;
    damage.Record(current, {.regions = input, .full_image = false, .baseline = {7U, 1U}});
  }
  const auto coverage = damage.Since({7U, 1U}, current, 101U);
  REQUIRE_FALSE(coverage.full_image);
  REQUIRE(coverage.regions.size() == expected.size());
  CHECK(coverage.regions.size() <= 8U);
  for (const auto rectangle : expected)
    CHECK(std::ranges::find(coverage.regions, rectangle) != coverage.regions.end());
  std::size_t area = 0U;
  ImageWorkspaceRegion hull = input.front();
  for (const auto rectangle : input) {
    if (rectangle.x1 >= rectangle.x2 || rectangle.y1 >= rectangle.y2)
      continue;
    // CLEANUP-IGNORE: Independent geometric oracle; reusing the production merge would make the coverage bound circular.
    hull.x1 = std::min(hull.x1, rectangle.x1);
    hull.y1 = std::min(hull.y1, rectangle.y1);
    hull.x2 = std::max(hull.x2, rectangle.x2);
    hull.y2 = std::max(hull.y2, rectangle.y2);
    for (auto y = rectangle.y1; y < rectangle.y2; ++y)
      for (auto x = rectangle.x1; x < rectangle.x2; ++x)
        CHECK(std::ranges::any_of(coverage.regions, [&](auto result) {
          return result.x1 <= x && x < result.x2 && result.y1 <= y && y < result.y2;
        }));
  }
  for (std::size_t index = 0U; index != coverage.regions.size(); ++index) {
    const auto rectangle = coverage.regions[index];
    area += static_cast<std::size_t>(rectangle.x2 - rectangle.x1) * (rectangle.y2 - rectangle.y1);
    for (std::size_t other = index + 1U; other != coverage.regions.size(); ++other) {
      const auto second = coverage.regions[other];
      CHECK_FALSE((rectangle.x1 < second.x2 && second.x1 < rectangle.x2 &&
                   rectangle.y1 < second.y2 && second.y1 < rectangle.y2));
    }
  }
  CHECK(area <= static_cast<std::size_t>(hull.x2 - hull.x1) * (hull.y2 - hull.y1));
}

TEST_CASE("Workspace damage preserves exact chains and empty coverage lifetime", tags) {
  ImageWorkspaceDamage damage;
  const ImageWorkspaceRegion patch{1, 2, 3, 4};
  damage.Record({7U, 2U}, {.regions = {&patch, 1U}, .full_image = false, .baseline = {7U, 1U}});
  damage.Record({7U, 2U}, {});  // Duplicate publication cannot replace the recorded change.
  damage.Record({}, {});
  auto coverage = damage.Since({7U, 1U}, {7U, 2U}, 31U);
  REQUIRE_FALSE(coverage.full_image);
  REQUIRE(coverage.regions.size() == 1U);
  CHECK(coverage.regions.front() == patch);
  damage.Record({7U, 3U}, {.full_image = false, .baseline = {7U, 2U}});
  CHECK(coverage.regions.front() == patch);  // Recording does not overwrite the retained result.
  for (const auto baseline : {ImageWorkspaceContent{7U, 2U}, ImageWorkspaceContent{7U, 3U}}) {
    coverage = damage.Since(baseline, {7U, 3U}, 32U);
    REQUIRE_FALSE(coverage.full_image);
    REQUIRE(coverage.regions.size() == 1U);
    CHECK(coverage.regions.front() == ImageWorkspaceRegion{});
    CHECK(coverage.allocation_identity == 32U);
    CHECK(coverage.baseline == baseline);
  }
  CHECK(damage.Since({}, {7U, 3U}, 32U).full_image);
  CHECK(damage.Since({7U, 3U}, {8U, 3U}, 32U).full_image);
  damage.Record({7U, 5U}, {.full_image = false, .baseline = {7U, 4U}});
  CHECK(damage.Since({7U, 3U}, {7U, 5U}, 32U).full_image);
  ImageWorkspaceDamage bounded;
  for (std::uint64_t revision = 2U; revision <= 65U; ++revision)
    bounded.Record({7U, revision},
                   {.regions = {&patch, 1U}, .full_image = false, .baseline = {7U, revision - 1U}});
  CHECK_FALSE(bounded.Since({7U, 1U}, {7U, 65U}, 33U).full_image);
  bounded.Record({7U, 66U}, {.full_image = false, .baseline = {7U, 65U}});
  CHECK(bounded.Since({7U, 1U}, {7U, 66U}, 33U).full_image);
  CHECK_FALSE(bounded.Since({7U, 2U}, {7U, 66U}, 33U).full_image);
}

TEST_CASE("Workspace damage merges extreme coordinates without extent arithmetic", tags) {
  const auto low = std::numeric_limits<std::int32_t>::min(),
             high = std::numeric_limits<std::int32_t>::max();
  const std::array<ImageWorkspaceRegion, 2U> regions{{{low, low, 0, high}, {0, low, high, high}}};
  ImageWorkspaceDamage damage;
  damage.Record({7U, 2U}, {.regions = regions, .full_image = false, .baseline = {7U, 1U}});
  const auto coverage = damage.Since({7U, 1U}, {7U, 2U}, 101U);
  REQUIRE_FALSE(coverage.full_image);
  REQUIRE(coverage.regions.size() == 1U);
  CHECK(coverage.regions.front() == ImageWorkspaceRegion{low, low, high, high});
}
}  // namespace
}  // namespace mmltk::frameworks::gpu
