#include "test_support/image_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "device_execution_fixture.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <span>
#include <stop_token>
#include <utility>
#include <catch2/matchers/catch_matchers.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string_view>
#include <stdexcept>
#include "fake_image_backend.h"

namespace mmltk::frameworks::gpu {
namespace {
namespace test = mmltk::testsupport;
using std::chrono_literals::operator""s;

void check_quarantined_source(std::unique_ptr<SystemImageRuntime>& source,
                              const test_support::FakeImageBackend& backend) {
  CHECK_FALSE(source->Borrow().valid());
  CHECK_THROWS_WITH(source->Publish(8U, 8U, [](auto, auto, auto) {}),
                    "image product storage is quarantined");
  source.reset();
  CHECK(backend.planes_freed == 0U);
}

using test_support::FakeImageBackend;
using test_support::FillFakePlanes;
using test_support::make_clean_semantic_runtime;
using test_support::RuntimeFactory;

TEST_CASE("Native image handoffs preserve both planes between every visible GPU pair",
          "[gpu][hardware][multi_gpu]") {
  const int count = test::checked_cuda_device_count();
  if (count == 0)
    SKIP("No CUDA-visible device; native image handoffs remain unverified");
  const auto backend = cuda_image_copy_backend();
  for (int source_device = 0; source_device < count; ++source_device) {
    for (int receiver_device = 0; receiver_device < count; ++receiver_device) {
      CAPTURE(source_device, receiver_device);
      auto source = std::make_unique<SystemImageRuntime>(SystemImageRuntimeConfig{
        .device = source_device, .output_layout = ImageProductLayout::CleanAndSemantic});
      SystemImageRuntime receiver{
        {.device = receiver_device, .output_layout = ImageProductLayout::CleanAndSemantic}};
      const auto expected_path = source_device == receiver_device ? ImageCopyPath::SameDevice
                                 : backend->CanAccessPeer(receiver_device, source_device)
                                     ? ImageCopyPath::Peer
                                     : ImageCopyPath::PinnedStaging;
      ImageStorageFootprint high_water{};
      for (const std::uint32_t width : {7U, 13U, 7U}) {
        source->BeginWork();
        source->Publish(
            width, 5U, [width](const auto clean, const auto semantic, const auto stream) {
              for (const auto& plane : {clean, semantic}) {
                const auto fill = static_cast<unsigned char>(
                    width + (plane.descriptor.kind == ImagePlaneKind::Clean ? 17U : 83U));
                REQUIRE(cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes, fill,
                                          plane.descriptor.row_bytes(), plane.descriptor.height,
                                          reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
              }
            });
        const auto paths = receiver.CopyFrom(source->Borrow());
        CHECK(paths[0U] == expected_path);
        CHECK(paths[1U] == expected_path);
        const auto storage = receiver.OutputStorageFootprint();
        if (high_water.device_bytes != 0U && width == 7U) {
          CHECK(storage.device_bytes == high_water.device_bytes);
          CHECK(storage.pinned_bytes == high_water.pinned_bytes);
          // The receiver's completed copy must survive source teardown.
          CHECK(source->Retire().safe_to_destroy);
          source.reset();
        }
        high_water = storage;
        auto copied = test::require_borrowed_image(receiver);
        REQUIRE(copied.plane_count() == 2U);
        for (std::size_t index = 0U; index < copied.plane_count(); ++index) {
          const auto plane = copied.plane(index).plane();
          CHECK(copied.plane(index).device() == receiver_device);
          copied.plane(index).context().Bind();
          std::array<unsigned char, 13U * 5U * 4U> bytes{};
          mmltk::frameworks::gpu::test_support::read_plane(
              plane, std::as_writable_bytes(std::span(bytes)));
          const auto fill = static_cast<unsigned char>(width + (index == 0U ? 17U : 83U));
          CHECK(std::all_of(bytes.begin(), bytes.begin() + width * 5U * 4U,
                            [fill](auto value) { return value == fill; }));
        }
      }
      CHECK(receiver.Retire().safe_to_destroy);
    }
  }
}

TEST_CASE("receiver selects same peer and reusable staged copy paths") {
  auto backend = std::make_shared<FakeImageBackend>();
  SystemImageRuntime source{{.device = 0, .backend = backend}};
  source.Publish(16U, 8U, [](auto, auto, auto) {});
  SystemImageRuntime same{{.device = 0, .backend = backend}};
  CHECK(same.CopyFrom(source.Borrow())[0U] == ImageCopyPath::SameDevice);
  CHECK(backend->same_copies == 1U);
  backend->peer_access = true;
  SystemImageRuntime peer{{.device = 1, .backend = backend}};
  CHECK(peer.CopyFrom(source.Borrow())[0U] == ImageCopyPath::Peer);
  CHECK(backend->peer_copies == 1U);
  CHECK(backend->pinned_allocated == 0U);
  backend->peer_access = false;
  SystemImageRuntime staged{{.device = 2, .backend = backend}};
  CHECK(staged.CopyFrom(source.Borrow())[0U] == ImageCopyPath::PinnedStaging);
  CHECK(staged.CopyFrom(source.Borrow())[0U] == ImageCopyPath::PinnedStaging);
  const auto copied_revision = staged.OutputFacts().revision;
  staged.Publish(16U, 8U, [](auto, auto, auto) {});
  CHECK(staged.OutputFacts().revision > copied_revision);
  CHECK(backend->pinned_allocated == 1U);
  CHECK(backend->pinned_receiver_device == 2);
  CHECK(staged.OutputFacts().staging_capacity_bytes == 16U * 8U * 4U);
  CHECK(backend->staged_downloads == 2U);
  CHECK(backend->staged_uploads == 2U);
}

TEST_CASE("output storage sums every physical plane and slot at retained high water") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = make_clean_semantic_runtime(backend);
  source.Publish(16U, 8U, [](auto, auto, auto) {});
  SystemImageRuntime receiver{{.device = 1,
                               .backend = backend,
                               .output_layout = ImageProductLayout::CleanAndSemantic,
                               .output_buffer_count = 2U}};
  CHECK(receiver.OutputStorageFootprint().device_bytes == 0U);
  CHECK(receiver.OutputStorageFootprint().pinned_bytes == 0U);
  backend->peer_access = false;
  static_cast<void>(receiver.CopyFrom(source.Borrow()));
  auto first = receiver.Completed();
  const auto one = receiver.OutputStorageFootprint();
  CHECK(one.device_bytes == 2U * 16U * 4U * 8U);
  CHECK(one.pinned_bytes == 2U * 16U * 4U * 8U);
  static_cast<void>(receiver.CopyFrom(source.Borrow()));
  const auto both = receiver.OutputStorageFootprint();
  CHECK(both.device_bytes == 4U * 16U * 4U * 8U);
  CHECK(both.pinned_bytes == 4U * 16U * 4U * 8U);
  first = {};
  auto candidate = receiver.AcquireOutput();
  receiver.Publish(candidate, 4U, 2U, [](auto, auto, auto) {});
  // Uncommitted smaller logical output retains its exact physical allocation.
  CHECK(receiver.OutputStorageFootprint().device_bytes == both.device_bytes);
  CHECK(receiver.OutputStorageFootprint().pinned_bytes == both.pinned_bytes);
  receiver.CommitOutput(std::move(candidate));
  CHECK(receiver.OutputFacts().capacity_width == 16U);
  CHECK(receiver.OutputFacts().capacity_height == 8U);
  CHECK(receiver.OutputStorageFootprint().device_bytes == both.device_bytes);
  CHECK(receiver.OutputStorageFootprint().pinned_bytes == both.pinned_bytes);
}

TEST_CASE("borrowed image storage remains stable until receiver completion") {
  auto backend = std::make_shared<FakeImageBackend>();
  {
    SystemImageRuntime runtime{{.device = 0, .backend = backend}};
    runtime.Publish(8U, 8U, [](auto, auto, auto) {});
    auto borrowed = runtime.Borrow();
    SystemImageRuntime::CompletedOutput baseline;
    // CLEANUP-IGNORE: Independent retained-plane and receiver-copy tests probe blocked output admission before different release and retry paths.
    auto reservation =
        test::launch_async([&] { return runtime.TryAcquireOutput(baseline).valid(); });
    REQUIRE_FALSE(test::await_test_future(reservation, "held-reader reservation"));
    auto writer =
        test::launch_async([&runtime] { runtime.Publish(16U, 16U, [](auto, auto, auto) {}); });
    test::ScopedTestCleanup release_borrow{[&] { borrowed = {}; }};
    borrowed = {};
    test::await_test_future(writer, "released single-slot writer");
    std::atomic_bool reader_released{false};
    bool caught = false;
    try {
      test::TestGate reader_gate{"test-side exception with physical read held"};
      std::promise<std::uint64_t> reader_ready;
      auto reader = test::launch_async([&] {
        {
          auto read = runtime.Borrow();
          reader_ready.set_value(read.valid() ? read.plane(0U).revision() : 0U);
          reader_gate.ArriveAndWait();
        }
        reader_released.store(true, std::memory_order_release);
      });
      const auto release_reader = release_on_exit(reader_gate);
      REQUIRE(reader_gate.WaitEntered(1s));
      CHECK(test::await_test_promise(reader_ready, "exception reader revision") ==
            runtime.OutputFacts().revision);
      CHECK_FALSE(reader_released.load(std::memory_order_acquire));
      throw std::runtime_error("test-side read failure");
    } catch (const std::runtime_error& error) {
      CHECK(std::string_view{error.what()} == "test-side read failure");
      caught = true;
    }
    CHECK(caught);
    CHECK(reader_released.load(std::memory_order_acquire));
    CHECK(runtime.TryAcquireOutput(baseline).valid());
  }
  CHECK(backend->planes_freed.load() == backend->planes_allocated.load());
  CHECK(backend->streams_destroyed == 1U);
  CHECK(backend->contexts_destroyed == 1U);
}

TEST_CASE("multi-plane products copy atomically and reject self copy") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = make_clean_semantic_runtime(backend, ImageProductLayout::CleanAndSemantic);
  source.Publish(16U, 8U, FillFakePlanes{.clean = 0x31, .semantic = 0x72});
  auto receiver = make_clean_semantic_runtime(backend, ImageProductLayout::CleanAndSemantic);
  const auto paths = receiver.CopyFrom(source.Borrow());
  CHECK(paths[0U] == ImageCopyPath::SameDevice);
  CHECK(paths[1U] == ImageCopyPath::SameDevice);
  auto product = test::require_borrowed_image(receiver);
  CHECK(product.plane_count() == 2U);
  CHECK(product.plane(1U).plane().descriptor.kind == ImagePlaneKind::Semantic);
  CHECK(*reinterpret_cast<const std::uint8_t*>(product.plane(0U).plane().data) == 0x31U);
  CHECK(*reinterpret_cast<const std::uint8_t*>(product.plane(1U).plane().data) == 0x72U);
  product = {};
  CHECK_THROWS_AS(receiver.CopyFrom(receiver.Borrow()), std::invalid_argument);
}

TEST_CASE("receiver-owned missing planes initialize before borrowed-source copies") {
  auto backend = std::make_shared<FakeImageBackend>();
  SystemImageRuntime source{{.device = 0, .backend = backend}};
  source.Publish(8U, 4U, FillFakePlanes{.clean = 0x37});
  SystemImageRuntime receiver{
    {.device = 0, .backend = backend, .input_layout = ImageProductLayout::CleanAndSemantic}};
  CHECK_THROWS_AS(receiver.CopyInputFrom(source.Borrow()), std::invalid_argument);
  const auto before = backend->same_copies.load();
  const auto failing_initializer = [&](const auto plane, auto) {
    CHECK(plane.descriptor.kind == ImagePlaneKind::Semantic);
    CHECK(backend->same_copies.load() == before);
    throw std::runtime_error("initializer failure");
  };
  CHECK_THROWS(receiver.CopyInputFrom(source.Borrow(), failing_initializer));
  CHECK(backend->same_copies.load() == before);
  CHECK_FALSE(receiver.BorrowInput().valid());
  const auto paths = receiver.CopyInputFrom(source.Borrow(), [&](const auto plane, auto) {
    CHECK(backend->same_copies.load() == before);
    test_support::Fill(plane, 0);
  });
  CHECK(paths[0U] == ImageCopyPath::SameDevice);
  CHECK(backend->same_copies.load() == before + 1U);
  const auto product = receiver.BorrowInput();
  test::require_layered_image(product);
  CHECK(*reinterpret_cast<const std::uint8_t*>(product.plane(0U).plane().data) == 0x37U);
  CHECK(*reinterpret_cast<const std::uint8_t*>(product.plane(1U).plane().data) == 0U);
}

TEST_CASE("failed single-plane mutations invalidate receiver storage") {
  auto backend = std::make_shared<FakeImageBackend>();
  DeviceContext context{0, backend};
  ImageStream stream{context};
  ImageBuffer receiver{context};
  receiver.Write(stream, ImagePlaneKind::Clean, 8U, 8U, [](auto, auto) {});
  REQUIRE(receiver.Borrow().valid());
  CHECK_THROWS(receiver.Write(stream, ImagePlaneKind::Clean, 16U, 16U,
                              [](auto, auto) { throw std::runtime_error("submit failure"); }));
  CHECK_FALSE(receiver.Borrow().valid());
  // CLEANUP-IGNORE: Independent runtime and receiver tests publish an initial product before exercising different storage and failure transitions.
  SystemImageRuntime source{{.device = 0, .backend = backend}};
  source.Publish(8U, 8U, [](auto, auto, auto) {});
  receiver.Write(stream, ImagePlaneKind::Clean, 8U, 8U, [](auto, auto) {});
  backend->FailAfter(FakeImageBackend::FailurePoint::Copy);
  CHECK_THROWS(receiver.CopyFrom(stream, std::move(source.Borrow()).TakePlane(0U)));
  CHECK_FALSE(receiver.Borrow().valid());
}

TEST_CASE(
    "staged scalar copies reserve receiver memory before producer synchronization and reuse it "
    "after refusal") {
  auto backend = std::make_shared<FakeImageBackend>();
  backend->pitch_padding_bytes = 12U;
  SystemImageRuntime source{{.device = 0, .backend = backend}};
  source.Publish(7U, 5U, FillFakePlanes{.clean = 0x56});
  DeviceContext context{1, backend};
  ImageStream stream{context};
  ImageBuffer receiver{context};
  const auto copy = [&] {
    return receiver.CopyFrom(stream, std::move(source.Borrow()).TakePlane(0U));
  };
  const auto settlements = backend->synchronized.load();
  backend->FailAfter(FakeImageBackend::FailurePoint::SynchronizeEvent);
  CHECK_THROWS_WITH(copy(), "injected image backend failure");
  CHECK(receiver.staging_capacity_bytes() == 7U * 5U * 4U);
  CHECK(backend->synchronized == settlements);
  CHECK(backend->staged_downloads == 0U);
  CHECK_FALSE(receiver.Borrow().valid());
  CHECK(copy() == ImageCopyPath::PinnedStaging);
  CHECK(backend->pinned_allocated == 1U);
  CHECK(backend->staged_downloads == 1U);
  CHECK(backend->staged_uploads == 1U);
  const auto received = receiver.Borrow();
  REQUIRE(received.valid());
  const auto plane = received.plane();
  CHECK(*reinterpret_cast<const std::uint8_t*>(plane.data + 4U * plane.descriptor.pitch_bytes +
                                               27U) == 0x56U);
}

TEST_CASE("failed product growth never exposes mixed planes") {
  auto [backend, runtime] =
      test_support::FakeImageRuntime(ImageProductLayout::CleanAndSemantic, 1U);
  runtime.Publish(8U, 8U, [](auto, auto, auto) {});
  REQUIRE(runtime.Borrow().valid());
  backend->FailAfter(FakeImageBackend::FailurePoint::AllocatePlane, 1U);
  CHECK_THROWS(runtime.Publish(16U, 16U, [](auto, auto, auto) {}));
  CHECK(runtime.OutputFacts().revision == 0U);
  CHECK_FALSE(runtime.Borrow().valid());
}

TEST_CASE("partial layered receiver copies settle before failure releases source custody") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = make_clean_semantic_runtime(backend);
  source.Publish(8U, 8U, FillFakePlanes{.clean = 17, .semantic = 93});
  auto receiver = make_clean_semantic_runtime(backend);
  const auto settled = backend->synchronized.load();
  backend->FailAfter(FakeImageBackend::FailurePoint::Copy, 1U);
  CHECK_THROWS_WITH(receiver.CopyFrom(source.Borrow()), "injected image backend failure");
  CHECK(backend->same_copies.load() == 1U);
  CHECK(backend->synchronized.load() == settled + 1U);
  CHECK_FALSE(receiver.Borrow().valid());
  source.Publish(8U, 8U, [](auto, auto, auto) {});
  CHECK(receiver.CopyFrom(source.Borrow())[0U] == ImageCopyPath::SameDevice);
}

TEST_CASE("scalar receiver copies settle an enqueued read before event-record failure escapes") {
  auto backend = std::make_shared<FakeImageBackend>();
  DeviceContext context{0, backend};
  ImageStream stream{context};
  ImageBuffer source{context}, receiver{context};
  source.Write(stream, ImagePlaneKind::Clean, 8U, 8U,
               [](auto clean, auto) { test_support::Fill(clean, 17); });
  const auto settled = backend->synchronized.load();
  backend->FailAfter(FakeImageBackend::FailurePoint::RecordEvent);
  CHECK_THROWS_WITH(receiver.CopyFrom(stream, source.Borrow()), "injected image backend failure");
  CHECK(backend->same_copies.load() == 1U);
  CHECK(backend->synchronized.load() == settled + 1U);
  CHECK_FALSE(receiver.Borrow().valid());
  CHECK(receiver.CopyFrom(stream, source.Borrow()) == ImageCopyPath::SameDevice);
}

struct DeferredProducer final {
  std::shared_ptr<FakeImageBackend> backend = [] {
    auto result = std::make_shared<FakeImageBackend>();
    result->defer_events = true;
    return result;
  }();
  std::unique_ptr<test::TestGate> event_gate =
      backend->HoldEventWaits("deferred producer event wait");
  SystemImageRuntime source = make_clean_semantic_runtime(backend);

  DeferredProducer() {
    source.Publish(8U, 8U, [](auto, auto, auto) {});
  }

  void Complete() {
    event_gate->Release();
    backend->CompleteEvents();
  }
};

void check_deferred_source_custody(SystemImageRuntime& source, const test::TestGate& event_gate) {
  REQUIRE(event_gate.WaitEntered(1s));
  CHECK(source.OutputFacts().revision == 1U);
  SystemImageRuntime::CompletedOutput baseline;
  // The reader acquired its borrow on the asynchronous task. This thread
  // probes reservation without recursively acquiring that task's locks.
  REQUIRE_FALSE(source.TryAcquireOutput(baseline).valid());
}

TEST_CASE("external image readers await a delayed producer while retaining its exact product") {
  DeferredProducer producer;
  const auto& backend = producer.backend;
  auto& source = producer.source;
  DeviceContext context{0, backend};
  ImageStream stream{context};
  auto reading = test::launch_async([&stream, &source] {
    auto product = source.Borrow();
    stream.Await(product);
    return product.plane(0U).revision();
  });
  // CLEANUP-IGNORE: The deferred-custody checker and release guard are shared; external stream readers and receiver copies complete different asynchronous owners.
  test::ScopedTestCleanup release_reader{[&] { producer.Complete(); }};
  check_deferred_source_custody(source, *producer.event_gate);
  producer.Complete();
  CHECK(test::await_test_future(reading, "external reader completion") == 1U);
  CHECK_THROWS_AS(stream.Await(BorrowedImageProductReadView{}), std::invalid_argument);
  auto other = make_clean_semantic_runtime(std::make_shared<FakeImageBackend>());
  other.Publish(8U, 8U, [](auto, auto, auto) {});
  CHECK_THROWS_AS(stream.Await(other.Borrow()), std::invalid_argument);
}

TEST_CASE(
    "terminal product custody retains pixels without blocking source shutdown or later writers") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend});
  source->Publish(8U, 8U, FillFakePlanes{.clean = 73});
  auto borrowed = source->Borrow();
  const auto data = borrowed.plane(0U).plane().data;
  borrowed.Quarantine();
  CHECK_FALSE(borrowed.valid());
  check_quarantined_source(source, *backend);
  CHECK(backend->contexts_destroyed == 0U);
  CHECK(*reinterpret_cast<const unsigned char*>(data) == 73U);
  // The fake has no pending GPU work; explicitly ending custody is safe here.
  borrowed = {};
  CHECK(backend->planes_freed == 1U);
  CHECK(backend->contexts_destroyed == 1U);
}

TEST_CASE(
    "receiver completion releases product access across threads but retains physical storage") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0,
                               .backend = backend,
                               .output_layout = ImageProductLayout::CleanAndSemantic,
                               .output_buffer_count = 1U});
  source->Publish(8U, 8U, [](auto, auto, auto) {});
  std::atomic<unsigned> available{0U};
  source->SetOutputAvailableSink([&] { available.fetch_add(1U); });
  std::optional<ImageProductReadCompletion> completion;
  std::future<void> writer, callback;
  test::ScopedTestCleanup release_completion{[&] {
    if (completion)
      completion->Complete();
  }};
  // Conversion unlocks this thread's shared locks; the callback owns only
  // the counted receiver access, so completing it on another thread is valid.
  completion.emplace(source->Borrow());
  CHECK(completion->pending());
  const auto before = available.load();
  SystemImageRuntime::CompletedOutput baseline;
  REQUIRE_FALSE(source->TryAcquireOutput(baseline).valid());
  writer = test::launch_async([&] { source->Publish(8U, 8U, [](auto, auto, auto) {}); });
  callback = test::launch_async([&] { completion->Complete(); });
  test::await_test_future(callback, "receiver completion callback");
  CHECK_FALSE(completion->pending());
  CHECK(available.load() > before);
  // A one-slot producer can reuse its planes before diagnostic ownership of
  // the old physical handles is destroyed, without waiting for another sync.
  test::await_test_future(writer, "writer", 1s);
  CHECK(backend->planes_allocated == 2U);
  completion->Complete();
  source.reset();
  CHECK(backend->planes_freed == 0U);
  completion.reset();
  CHECK(backend->planes_freed == 2U);
  CHECK(backend->contexts_destroyed == 1U);
}

TEST_CASE("unproved completion quarantines access without releasing physical custody") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend});
  source->Publish(8U, 8U, [](auto, auto, auto) {});
  std::optional<ImageProductReadCompletion> completion;
  completion.emplace(source->Borrow());
  completion->Quarantine();
  CHECK_FALSE(completion->pending());
  check_quarantined_source(source, *backend);
  completion.reset();
  CHECK(backend->planes_freed == 1U);
}

TEST_CASE(
    "unprovable receiver copies quarantine source storage and preserve ordinary runtime "
    "retirement") {
  auto backend = std::make_shared<FakeImageBackend>();
  auto source = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend});
  auto receiver = std::make_unique<SystemImageRuntime>(
      SystemImageRuntimeConfig{.device = 0, .backend = backend});
  source->Publish(8U, 8U, [](auto, auto, auto) {});
  backend->FailPersistently(FakeImageBackend::FailurePoint::Bind);
  CHECK_THROWS_WITH(receiver->CopyFrom(source->Borrow()), "injected image backend failure");
  CHECK_FALSE(source->Borrow().valid());
  CHECK_THROWS(source->Publish(8U, 8U, [](auto, auto, auto) {}));
  // Restore the fake's established completion boundary before ordinary teardown.
  backend->FailAfter(FakeImageBackend::FailurePoint::None);
  source.reset();
  CHECK(backend->planes_freed == 0U);
  CHECK(backend->contexts_destroyed == 0U);
  receiver.reset();
  CHECK(backend->planes_freed == 2U);
  CHECK(backend->contexts_destroyed == 2U);
}

TEST_CASE("a quarantined scalar read retains its allocation after source destruction") {
  auto backend = std::make_shared<FakeImageBackend>();
  DeviceContext context{0, backend};
  ImageStream stream{context};
  auto source = std::make_unique<ImageBuffer>(context);
  source->Write(stream, ImagePlaneKind::Clean, 8U, 8U,
                [](auto clean, auto) { test_support::Fill(clean, 29); });
  auto borrowed = source->Borrow();
  const auto data = borrowed.plane().data;
  borrowed.Quarantine();
  CHECK_THROWS_WITH(source->Write(stream, ImagePlaneKind::Clean, 8U, 8U, [](auto, auto) {}),
                    "image storage is quarantined");
  source.reset();
  CHECK(backend->planes_freed == 0U);
  CHECK(*reinterpret_cast<const unsigned char*>(data) == 29U);
  borrowed = {};
  CHECK(backend->planes_freed == 1U);
}

TEST_CASE("receiver retains a product lease through deferred source completion") {
  DeferredProducer producer;
  const auto& backend = producer.backend;
  auto& source = producer.source;
  auto receiver = make_clean_semantic_runtime(backend);
  auto copy = test::launch_async([&] { return receiver.CopyFrom(source.Borrow()); });
  // CLEANUP-IGNORE: The deferred-custody checker and release guard are shared; external stream readers and receiver copies complete different asynchronous owners.
  test::ScopedTestCleanup release_copy{[&] { producer.Complete(); }};
  check_deferred_source_custody(source, *producer.event_gate);
  producer.Complete();
  static_cast<void>(test::await_test_future(copy, "deferred receiver copy"));
  CHECK(receiver.OutputFacts().revision == 1U);
}

TEST_CASE("admitted image copies preserve readers and refuse full capacity without waiting",
          "[gpu][image]") {
  auto backend = std::make_shared<FakeImageBackend>();
  SystemImageRuntime source{{.device = 0, .backend = backend}};
  source.Publish(4U, 4U, FillFakePlanes{.clean = 0x37});
  SystemImageRuntime receiver{{.device = 0, .backend = backend, .output_buffer_count = 2U}};
  SystemImageRuntime::CompletedOutput baseline;
  auto first = receiver.TryAcquireOutput(baseline);
  REQUIRE(first.valid());
  CHECK(receiver.CopyFrom(first, source.Borrow())[0U] == ImageCopyPath::SameDevice);
  auto retained = receiver.CommitOutput(std::move(first));
  auto reader = retained.Borrow();
  auto second = receiver.TryAcquireOutput(baseline);
  REQUIRE(second.valid());
  static_cast<void>(receiver.CopyFrom(second, source.Borrow()));
  auto latest = receiver.CommitOutput(std::move(second));
  auto latest_reader = latest.Borrow();
  REQUIRE_FALSE(receiver.TryAcquireOutput(baseline).valid());
  std::stop_source cancelled;
  cancelled.request_stop();
  CHECK_FALSE(receiver.AcquireOutput(cancelled.get_token(), receiver.Completed()).valid());
  CHECK(*reinterpret_cast<const std::uint8_t*>(reader.plane(0U).plane().data) == 0x37U);
  CHECK_THROWS_AS(receiver.CopyFrom({}), std::invalid_argument);
  reader = {};
  retained = {};
  auto available = receiver.TryAcquireOutput(baseline);
  REQUIRE(available.valid());
  available = {};
  CHECK(receiver.Completed().revision() == latest.revision());
}
}  // namespace
}  // namespace mmltk::frameworks::gpu
