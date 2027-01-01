#include "support/observed_screen.h"
#include "test_support/link_wrap.h"
#include <pipewire/stream.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fcntl.h>
#include <drm_fourcc.h>
#include <string>
#include "backend/media/capture/screen/pipewire_support.h"
#include <spa/param/video/format-utils.h>
#include <atomic>
#include <chrono>
#include <string_view>

namespace {
struct DequeueBurst {
  bool corrupt_last;
  std::array<pw_buffer*, 2> held{};
  unsigned received{}, returned{};
  std::atomic_uint64_t selected_pts{};
};

std::atomic<DequeueBurst*> burst{};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(pw_stream_dequeue_buffer, decltype(pw_stream_dequeue_buffer));

extern "C" pw_buffer* __wrap_pw_stream_dequeue_buffer(pw_stream* stream) {
  auto* test = burst.load();
  if (!test)
    return __real_pw_stream_dequeue_buffer(stream);
  const auto* props = pw_stream_get_properties(stream);
  const auto* role = props ? pw_properties_get(props, PW_KEY_MEDIA_CATEGORY) : nullptr;
  if (!role || std::string_view(role) != "Capture")
    return __real_pw_stream_dequeue_buffer(stream);
  if (test->received < test->held.size()) {
    auto* next = __real_pw_stream_dequeue_buffer(stream);
    if (!next)
      return nullptr;
    test->held[test->received++] = next;
    if (test->received < test->held.size())
      return nullptr;
    auto header = [&](unsigned index) {
      return static_cast<spa_meta_header*>(spa_buffer_find_meta_data(
          test->held[index]->buffer, SPA_META_Header, sizeof(spa_meta_header)));
    };
    if (test->corrupt_last)
      header(1)->flags |= SPA_META_HEADER_FLAG_CORRUPTED;
    test->selected_pts = header(test->corrupt_last ? 0 : 1)->pts;
  }
  return test->returned < test->held.size() ? test->held[test->returned++] : nullptr;
}

namespace mmltk::backend::media::capture {
using namespace test_support;

TEST_CASE(
    "A burst publishes its newest valid monitor buffer while the prior borrowed frame remains "
    "stationary") {
  DequeueBurst delivered{.corrupt_last = GENERATE(false, true)};
  ScreenCaptureFixture fixture({.pattern = {.width = 32, .height = 32}});
  ObservedScreen monitor(fixture);
  const testsupport::ScopedTestCleanup clear([&] { burst.store(nullptr); });
  auto old = monitor.frame();
  const auto borrowed = fixture.submissions(old.frame().planes[0].fd);
  burst.store(&delivered);
  ScreenFrameLease selected;
  monitor.wait([&] {
    auto input = monitor.source.acquire(old.frame().sequence);
    if (!input || !delivered.selected_pts || input.frame().capture_ns != delivered.selected_pts)
      return false;
    selected = std::move(input);
    return true;
  });
  auto stationary = monitor.source.acquire();
  REQUIRE(stationary);
  CHECK(stationary.frame().sequence == selected.frame().sequence);
  CHECK_FALSE(monitor.source.acquire(selected.frame().sequence));
  CHECK(fixture.submissions(old.frame().planes[0].fd) == borrowed);
}

TEST_CASE("PipeWire cap changes retain the monitor and exact fractional capabilities") {
  const bool variable = GENERATE(false, true);
  const SourceRate source{60000, 1001}, cap{30000, 1001}, slower{15000, 1001};
  ScreenCaptureFixture fixture({.pattern = {.rate = source, .variable_rate = variable}});
  ObservedScreen monitor(fixture);
  auto original = monitor.frame();
  const auto& first = original.frame();
  monitor.wait([&] { return monitor.source.rates().source == source; });
  REQUIRE(first.storage == ScreenStorage::SharedMemory);
  REQUIRE(first.planes[0].first_row);
  const auto issued = fixture.submissions(first.planes[0].fd);
  auto sequence = first.sequence;
  const auto initial_epoch = first.format_epoch;
  auto epoch = initial_epoch;
  const auto await_frame = [&](SourceRate expected, bool renegotiated, bool neutral = false) {
    ScreenFrameLease next;
    monitor.wait([&] {
      next = monitor.source.acquire(sequence);
      return next && next.frame().neutral == neutral &&
             (!renegotiated || next.frame().format_epoch > epoch) &&
             monitor.source.rates().negotiated == (variable ? SourceRate{} : expected);
    });
    CHECK(monitor.source.rates().source == source);
    CHECK(next.frame().geometry.identity == first.geometry.identity);
    if (!renegotiated)
      CHECK(next.frame().format_epoch == epoch);
    sequence = next.frame().sequence;
    epoch = next.frame().format_epoch;
  };
  monitor.source.set_rate_cap({60000, 2002});
  await_frame(cap, true);
  monitor.source.set_rate_cap(cap);
  // Only frames produced after this marker can satisfy the unchanged-format check.
  fixture.set_neutral(NeutralSignal::HeaderGap);
  await_frame(cap, false, true);
  fixture.set_neutral(NeutralSignal::None);
  await_frame(cap, false);
  monitor.source.set_rate_cap(slower);
  await_frame(slower, true);
  monitor.source.set_rate_cap({});
  await_frame(source, true);
  CHECK(first.format_epoch == initial_epoch);
  CHECK(epoch > initial_epoch);
  original.confirm_transfer();
  CHECK(first.planes[0].first_row[first.bytes_per_pixel] == MonitorPattern::bgr(1, 0)[0]);
  CHECK(fixture.submissions(first.planes[0].fd) == issued);
  REQUIRE(fixture.observations().monitor_selections == 1);
}

TEST_CASE("ScreenCast consent preserves cancellation, refusal and portal status") {
  const auto step = GENERATE(PortalStep::Create, PortalStep::Select, PortalStep::Start);
  const auto response = GENERATE(1U, 2U, 8U);
  ScreenCaptureFixture fixture({.refuse = step, .response = response});
  ObservedScreen monitor(fixture);
  const auto status = monitor.terminal();
  REQUIRE(status.code ==
          (response == 1 ? StatusCode::kPermissionCancelled : StatusCode::kPortalError));
  REQUIRE(status.message.find("response " + std::to_string(response)) != std::string::npos);
  const auto facts = fixture.observations();
  for (unsigned i = 0; i < facts.calls.size(); ++i)
    REQUIRE(facts.calls[i] == (i <= static_cast<unsigned>(step) ? 1U : 0U));
}

TEST_CASE(
    "Stopping during every portal stage releases a partial session and settles delayed replies") {
  const auto step =
      GENERATE(PortalStep::Create, PortalStep::Select, PortalStep::Start, PortalStep::Remote);
  ScreenCaptureFixture fixture({.delay = step});
  std::stop_source stop;
  ObservedScreen monitor(fixture, {}, stop.get_token());
  REQUIRE(fixture.wait_for(step));
  CHECK(monitor.source.authorized() == (step == PortalStep::Remote));
  CHECK_FALSE(monitor.source.acquire());
  stop.request_stop();
  REQUIRE(monitor.terminal().code == StatusCode::kPermissionCancelled);
  CHECK(monitor.source.operation_status().ok());
  REQUIRE(fixture.wait_for_close());
  if (step != PortalStep::Remote)
    REQUIRE(fixture.observations().request_closes == 1);
  fixture.resume();
  REQUIRE_FALSE(monitor.source.acquire());
}

TEST_CASE(
    "ScreenCast remote errors preserve explicit D-Bus failure and invalid descriptor selection") {
  const std::string error =
      GENERATE("org.freedesktop.portal.Error.NotAllowed", "org.freedesktop.DBus.Error.Failed", "");
  ScreenCaptureFixture fixture({.remote_error = error, .invalid_fd_index = error.empty()});
  ObservedScreen monitor(fixture);
  const auto result = monitor.terminal();
  REQUIRE(result.code == (error.ends_with("NotAllowed") ? StatusCode::kPermissionDenied
                                                        : StatusCode::kPortalError));
  REQUIRE(result.message.find(error.empty() ? "invalid FD-list index 2" : error) !=
          std::string::npos);
  REQUIRE(result.message.find("OpenPipeWireRemote") != std::string::npos);
  REQUIRE(fixture.wait_for_close());
}

TEST_CASE("Screen SHM refuses malformed producer layout before a frame can be borrowed") {
  const auto invalid = GENERATE(InvalidLayout::ShortChunk, InvalidLayout::ExcessOffset,
                                InvalidLayout::ShortStride, InvalidLayout::ExcessCrop);
  ScreenCaptureFixture fixture({.pattern = {.width = 15, .height = 13, .invalid = invalid}});
  ObservedScreen monitor(fixture);
  REQUIRE(monitor.terminal().code == StatusCode::kStreamError);
  REQUIRE_FALSE(monitor.source.acquire());
}

TEST_CASE("Unproved source retirement closes the stream without requeueing the held backing") {
  ScreenCaptureFixture fixture;
  ObservedScreen monitor(fixture);
  auto read = monitor.frame();
  const auto fd = read.frame().planes[0].fd;
  const auto count = fixture.submissions(fd);
  auto retained = std::move(read).quarantine({StatusCode::kCudaError, "unproved screen read"});
  REQUIRE(retained);
  REQUIRE(monitor.terminal().message == "unproved screen read");
  REQUIRE(fcntl(fd, F_GETFD) >= 0);
  fixture.remove_source();
  REQUIRE(fixture.wait_for_retirement(fd));
  REQUIRE(fixture.submissions(fd) == count);
}

TEST_CASE("Monitor loss remains available while its last physical read settles") {
  ScreenCaptureFixture fixture;
  ObservedScreen monitor(fixture);
  auto issued = monitor.frame();
  fixture.remove_source();
  monitor.wait([&] { return monitor.source.stopping(); });
  const auto operation = monitor.source.operation_status();
  REQUIRE(operation.code == StatusCode::kStreamError);
  REQUIRE_FALSE(monitor.source.terminal());
  auto backing =
      std::move(issued).quarantine({StatusCode::kCudaError, "unproved final screen read"});
  REQUIRE(backing);
  CHECK(monitor.terminal().message == "unproved final screen read");
  CHECK(monitor.source.operation_status().message == operation.message);
}

TEST_CASE("Portal closed before the first stream preserves the distinct terminal") {
  ScreenCaptureFixture fixture({.delay = PortalStep::Start});
  ObservedScreen monitor(fixture);
  REQUIRE(fixture.wait_for(PortalStep::Start));
  const auto locally_stopped = GENERATE(false, true);
  if (locally_stopped)
    monitor.source.request_stop();
  fixture.close_portal_session();
  REQUIRE(monitor.terminal().code ==
          (locally_stopped ? StatusCode::kPermissionCancelled : StatusCode::kPortalClosed));
  CHECK(monitor.source.operation_status().ok() == locally_stopped);
}

TEST_CASE(
    "An authorized source offering only incompatible formats settles without releasing the monitor "
    "node") {
  ScreenCaptureFixture fixture({.pattern = {.offers = FixtureFormats::Incompatible}});
  ObservedScreen source(fixture);
  const auto terminal = source.terminal();
  REQUIRE(terminal.code == StatusCode::kStreamError);
  REQUIRE_FALSE(terminal.message.empty());
  const auto observations = fixture.observations();
  REQUIRE(observations.monitor_selections == 1);
  REQUIRE(observations.calls[static_cast<unsigned>(PortalStep::Remote)] == 1);
  REQUIRE(observations.published == 0);
  REQUIRE(source.source.authorized());
  REQUIRE(observations.producer_registered);
}

// Real PipeWire formats with stand-in descriptors. The transfer suite exercises actual GBM.
struct DmaNegotiationFixture {
  ScreenCaptureFixture fixture{
    {.pattern = {.width = 16, .height = 12, .offers = FixtureFormats::NegotiationOnly}}};
  static constexpr ScreenDmaFormat bgr{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR};
  static constexpr ScreenDmaFormat rgb{DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR};
};

TEST_CASE_METHOD(DmaNegotiationFixture,
                 "Negotiation preserves the first rejected import across a second unconfirmed "
                 "candidate and exhaustion") {
  ObservedScreen source(fixture, {bgr, rgb});
  auto first = source.frame();
  auto generation = first.frame().geometry.identity.generation;
  const auto rejected = first.frame().format;
  REQUIRE(first.frame().storage == ScreenStorage::DmaBuf);
  first.reject_dma({StatusCode::kUnsupported, "first screen import failed"});
  first = {};
  auto replacement = source.frame(generation);
  REQUIRE(replacement.frame().storage == ScreenStorage::DmaBuf);
  REQUIRE(replacement.frame().format != rejected);
  CHECK(replacement.frame().geometry.identity.generation > generation);
  replacement.reject_dma({StatusCode::kUnsupported, "second screen import failed"});
  replacement = {};
  const auto terminal = source.terminal();
  REQUIRE(terminal.code == StatusCode::kUnsupported);
  REQUIRE(terminal.message == "first screen import failed");
  const auto facts = fixture.observations();
  REQUIRE(facts.monitor_selections == 1);
  REQUIRE(facts.producer_registered);
}

TEST_CASE_METHOD(DmaNegotiationFixture,
                 "Withdrawal during admission removes every matching DMA offer without "
                 "invalidating a borrowed frame") {
  constexpr auto timeout = std::chrono::seconds(8);
  testsupport::TestNotification changed;
  testsupport::TestGate admission("PipeWire before publication");
  std::atomic<bool> pause{};
  ScreenCaptureSession monitor({.dma_formats = {bgr, bgr, rgb, rgb},
                                .changed = [&] { testsupport::TestNotification::Notify(&changed); },
                                .bus_address = fixture.bus_address(),
                                .arrival =
                                    [&](SourceArrival) {
                                      if (pause.exchange(false))
                                        admission.ArriveAndWait();
                                    }});
  ScreenFrameLease old;
  REQUIRE(changed.Wait([&] { return bool(old = monitor.acquire()); }, timeout));
  REQUIRE(old.frame().storage == ScreenStorage::DmaBuf);
  const auto epoch = old.frame().format_epoch;
  const auto format = old.frame().format;
  const auto fd = old.frame().planes[0].fd;
  const auto issued = fixture.submissions(fd);
  pause = true;
  {
    const testsupport::AwaitedTestGate held(admission, timeout);
    auto latest = monitor.acquire();
    REQUIRE(latest);
    CHECK(latest.frame().format == format);
    REQUIRE(old.reject_dma({StatusCode::kUnsupported, "rejected while admitting"}));
    CHECK_FALSE(monitor.acquire());
    REQUIRE(latest.reject_dma({StatusCode::kUnsupported, "same pair rejected again"}));
    latest.confirm_transfer();
  }
  ScreenFrameLease replacement;
  REQUIRE(changed.Wait([&] { return bool(replacement = monitor.acquire()); }, timeout));
  CHECK(replacement.frame().storage == ScreenStorage::DmaBuf);
  CHECK(replacement.frame().format != format);
  CHECK(replacement.frame().format_epoch > epoch);
  CHECK(old.frame().format_epoch == epoch);
  CHECK(fixture.submissions(fd) == issued);
  old.confirm_transfer();
  CHECK(replacement.dma_refusal() == "rejected while admitting");
  replacement.confirm_transfer();
  CHECK(replacement.dma_refusal().empty());
  CHECK(fixture.observations().monitor_selections == 1);
}

TEST_CASE("Screen consumers wait for the producer to select its DMA modifier") {
  // This negotiation fixture supplies stand-in descriptors; GPU imports belong
  // to the transfer suite. Only the format-selection handshake is exercised.
  NegotiatingScreen screen;
  auto& source = screen.source;
  auto& fixture = screen.fixture;
  const auto first = source.frame();
  REQUIRE(first.frame().storage == ScreenStorage::DmaBuf);
  CHECK(first.frame().format.modifier == DRM_FORMAT_MOD_INVALID);
  const auto facts = fixture.observations();
  REQUIRE(facts.active_mode());
  CHECK(facts.active_mode()->format.modifier == DRM_FORMAT_MOD_INVALID);
  CHECK(facts.active_mode()->planes == first.frame().plane_count);
  CHECK(facts.format_offers == 1);
  CHECK(facts.monitor_selections == 1);
}

TEST_CASE("PipeWire producer mode follows the final format and its physical plane grant") {
  const MonitorPattern pattern{.width = 15, .height = 11, .rate = {120000, 2002}};
  ScreenCaptureFixture fixture({.pattern = pattern});
  ObservedScreen source(fixture);
  auto first = source.frame();
  const auto start = fixture.observations();
  REQUIRE(start.active_mode());
  const ScreenFixtureMode expected{{SPA_VIDEO_FORMAT_BGRx, 15, 11, std::nullopt, {60000, 1001}}, 1};
  REQUIRE(*start.active_mode() == expected);
  CHECK(first.frame().plane_count == expected.planes);
  const auto changes = start.negotiation.changes;
  SECTION("identical final callbacks and grants preserve continuity") {
    auto callbacks = start.negotiation;
    callbacks.finalize(expected.format);
    callbacks.grant(expected.planes);
    CHECK(callbacks.last_format == expected);
    CHECK(callbacks.changes == changes);
    callbacks.withdraw();
    callbacks.withdraw();
    callbacks.grant(expected.planes);
    CHECK_FALSE(callbacks.format_current);
    CHECK(callbacks.last_granted == expected);
    CHECK(callbacks.changes == changes + 1);
    callbacks.finalize(expected.format);
    callbacks.finalize(expected.format);
    REQUIRE(callbacks.format_current);
    REQUIRE(callbacks.last_format);
    CHECK(callbacks.last_format->planes == 0);
    callbacks.grant(expected.planes);
    CHECK(callbacks.last_format == expected);
    CHECK(callbacks.changes == changes + 2);
  }
  SECTION("relinking the same format retains borrowed storage and records the withdrawal") {
    const auto fd = first.frame().planes[0].fd;
    const auto submissions = fixture.submissions(fd);
    fixture.change(pattern);
    source.wait([&] {
      auto next = source.source.acquire(first.frame().sequence);
      return next && next.frame().format_epoch > first.frame().format_epoch;
    });
    const auto restored = fixture.observations();
    REQUIRE(restored.active_mode());
    CHECK(*restored.active_mode() == expected);
    CHECK(restored.negotiation.changes >= changes + 2);
    CHECK(fixture.submissions(fd) == submissions);
    CHECK(first.frame().planes[0].first_row[4] == MonitorPattern::bgr(1, 0)[0]);
    fixture.remove_source();
    const auto terminal = fixture.observations();
    CHECK_FALSE(terminal.active_mode());
    CHECK_FALSE(terminal.negotiation.format_current);
    CHECK(terminal.negotiation.last_granted == expected);
  }
}

TEST_CASE("Held input rejection preserves an independently completed replacement") {
  enum class Completion {
    OldOnly,
    ReplacementBefore,
    ReplacementAfter,
    NeutralThenPixels
  };
  const auto order = GENERATE(Completion::OldOnly, Completion::ReplacementBefore,
                              Completion::ReplacementAfter, Completion::NeutralThenPixels);
  ScreenCaptureFixture fixture(
      {.pattern = {.width = 16, .height = 12, .offers = FixtureFormats::NegotiationOnly}});
  ObservedScreen source(fixture, {{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}});
  auto old = source.frame();
  REQUIRE(old.frame().storage == ScreenStorage::DmaBuf);
  const auto issued = old.frame().format_epoch;
  fixture.change({.width = 18, .height = 11, .rgb = true});
  auto replacement = source.frame(old.frame().geometry.identity.generation);
  REQUIRE(replacement.frame().format_epoch > issued);
  const auto& input = replacement.frame();
  REQUIRE(input.storage == ScreenStorage::SharedMemory);
  REQUIRE(input.geometry.width() == 18);
  REQUIRE(input.geometry.height() == 11);
  REQUIRE_FALSE(input.bgr);
  // A real read of the replacement's mapped pixels, independent of another
  // format event. Only the old negotiation-only DMA result is simulated.
  auto complete = [&] {
    for (unsigned y = 0; y < input.geometry.height(); ++y) {
      const auto* row = input.planes[0].first_row + y * input.planes[0].stride;
      for (unsigned x = 0; x < input.geometry.width(); ++x) {
        const auto expected = MonitorPattern::bgr(x, y);
        const auto* pixel = row + x * input.bytes_per_pixel;
        REQUIRE(pixel[0] == expected[2]);
        REQUIRE(pixel[1] == expected[1]);
        REQUIRE(pixel[2] == expected[0]);
      }
    }
    replacement.confirm_transfer();
  };
  if (order == Completion::ReplacementBefore)
    complete();
  REQUIRE(old.reject_dma({StatusCode::kUnsupported, "old screen import failed"}));
  old.confirm_transfer();  // A delayed completion for the rejected input.
  CHECK(old.frame().format_epoch == issued);
  if (order != Completion::ReplacementBefore)
    CHECK(replacement.dma_refusal() == "old screen import failed");
  if (order == Completion::NeutralThenPixels) {
    fixture.set_neutral(NeutralSignal::HeaderGap);
    ScreenFrameLease neutral;
    source.wait([&] {
      neutral = source.source.acquire(input.sequence);
      return neutral && neutral.frame().neutral;
    });
    neutral.confirm_transfer();
    CHECK(neutral.dma_refusal() == "old screen import failed");
    fixture.set_neutral(NeutralSignal::None);
  }
  if (order == Completion::ReplacementAfter || order == Completion::NeutralThenPixels)
    complete();
  if (order != Completion::OldOnly)
    CHECK(replacement.dma_refusal().empty());
  old = {};
  replacement = {};
  fixture.remove_source();
  const auto terminal = source.terminal();
  if (order == Completion::OldOnly)
    REQUIRE(terminal.message == "old screen import failed");
  else {
    REQUIRE(terminal.code == StatusCode::kStreamError);
    REQUIRE(terminal.message != "old screen import failed");
  }
  REQUIRE(fixture.observations().monitor_selections == 1);
}

TEST_CASE(
    "Authorized PipeWire frames survive source removal, renegotiation and ordered retirement") {
  const bool use_serial = GENERATE(true, false);
  const bool remove = GENERATE(true, false);
  ScreenCaptureFixture fixture({.pattern = {.width = 35, .height = 23}, .use_serial = use_serial});
  ObservedScreen monitor(fixture);
  auto original = monitor.frame();
  const auto& first = original.frame();
  REQUIRE(first.storage == ScreenStorage::SharedMemory);
  REQUIRE(fixture.observations().targeted_by_serial == use_serial);
  REQUIRE(first.geometry.width() == 35);
  REQUIRE(first.geometry.height() == 23);
  REQUIRE(first.planes[0].stride > 35 * 4);
  REQUIRE(fcntl(first.planes[0].fd, F_GETFD) >= 0);
  const auto original_pixel = first.planes[0].first_row[4 * 7];
  const auto issued = fixture.submissions(first.planes[0].fd);
  REQUIRE(fixture.wait_for_recycle());
  REQUIRE(fixture.submissions(first.planes[0].fd) == issued);
  fixture.change(
      {.width = 22, .height = 31, .transform = 1, .rgb = true, .bottom_up = true, .inset = 1});
  auto next = monitor.frame(first.geometry.identity.generation);
  REQUIRE(next.frame().geometry.width() == 29);
  REQUIRE(next.frame().geometry.height() == 20);
  REQUIRE(next.frame().planes[0].stride < 0);
  REQUIRE(next.frame().geometry.identity.session == first.geometry.identity.session);
  REQUIRE(next.frame().sequence > first.sequence);
  REQUIRE(fixture.observations().monitor_selections == 1);
  next = {};
  if (remove)
    fixture.remove_source();
  else
    monitor.source.request_stop();
  monitor.wait([&] { return monitor.source.stopping(); });
  REQUIRE_FALSE(monitor.source.terminal());
  REQUIRE(fcntl(first.planes[0].fd, F_GETFD) >= 0);
  REQUIRE(first.planes[0].first_row[4 * 7] == original_pixel);
  original = {};
  const auto status = monitor.terminal();
  REQUIRE(status.code == (remove ? StatusCode::kStreamError : StatusCode::kOk));
  REQUIRE(fixture.wait_for_close());
}
}  // namespace mmltk::backend::media::capture
