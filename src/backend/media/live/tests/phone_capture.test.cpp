#include "backend/media/live/detail/live_region.h"
#include "test_support/link_wrap.h"
#include "backend/media/codec_resources.h"
#include "backend/media/live/ingress/phone_capture.h"
#include "backend/media/live/live_session_controller.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

namespace mmltk::backend::media::live {
TEST_CASE("Phone starts processing on first picture and preserves crops across reconnects",
          "[live][phone]") {
  LiveRegion region({1920, 1080}, LiveSource::Phone);
  CHECK(region.facts().mode == LiveCaptureMode::WaitingForSource);
  REQUIRE(region.observe({1, 1}, {1280, 720}));
  CHECK(region.facts().mode == LiveCaptureMode::Processing);
  CHECK(region.output().capture.source == LiveSource::Phone);
  CHECK(region.output().extent == VisualExtent{1280, 720});
  const auto first = region.facts().identity;
  REQUIRE(region.edit(BeginLiveCrop{}));
  const LiveCrop assigned{first, {{320, 40, 640, 640}}, {{2, {"person"}}}};
  REQUIRE(region.edit(assigned));
  CHECK(region.facts().protected_slots[2]);
  region.disconnect_phone();
  CHECK_FALSE(region.facts().source_extent.valid());
  CHECK(region.facts().mode == LiveCaptureMode::WaitingForSource);
  CHECK(region.facts().routes.empty());
  CHECK(region.facts().default_routes.empty());
  CHECK(region.facts().protected_slots[2]);
  REQUIRE(region.observe({1, 1}, {1280, 720}));
  CHECK(region.facts().identity.generation > first.generation);
  CHECK(region.facts().mode == LiveCaptureMode::Processing);
  CHECK(region.output().capture.sampled == VisualRegion{320, 40, 640, 640});
  CHECK(region.facts().routes == assigned.routes);
  CHECK(region.facts().default_routes == assigned.routes);
  REQUIRE(region.observe({1, 1}, {320, 240}));
  CHECK(region.facts().crop_refusal);
  CHECK(region.facts().mode == LiveCaptureMode::Editing);
  REQUIRE(region.facts().rejected_placements.size() == 1);
  CHECK(region.facts().rejected_placements.front().route == assigned.routes.front());
  CHECK(region.facts().default_routes.empty());
  CHECK(region.facts().protected_slots[2]);
  const auto resized = region.facts().identity;
  REQUIRE(region.edit(LiveCrop{resized, {{10, 10, 64, 64}}, {{1}}}));
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(region.edit(LiveCrop{resized, {{10, 10, 48, 48}}, {{3}}}));
  CHECK(region.facts().protected_slots == LiveProtectedSlots{false, true, true, true});
  REQUIRE(region.edit(UndoLiveCrop{resized}));
  CHECK(region.facts().protected_slots == LiveProtectedSlots{false, true, true, false});
  REQUIRE(region.observe({1, 1}, {1280, 720}));
  CHECK(region.facts().default_routes == assigned.routes);
  CHECK(region.facts().default_regions == assigned.regions);
  region.disconnect_phone();
  CHECK(region.facts().protected_slots == LiveProtectedSlots{false, true, false, false});
}

namespace {
using std::chrono_literals::operator""s;

// Stand in only for the LAN sender. Use a real baseline IDR with white
// above black to exercise decode, orientation and pixel ownership in Live.
std::vector<std::uint8_t> make_picture(int width = 320, int height = 192) {
  auto* encoder = avcodec_find_encoder_by_name("libx264");
  REQUIRE(encoder);
  auto [ctx, frame, packet] = codec::Resources{encoder};
  REQUIRE(ctx);
  REQUIRE(frame);
  REQUIRE(packet);
  frame->width = ctx->width = width;
  frame->height = ctx->height = height;
  frame->format = ctx->pix_fmt = AV_PIX_FMT_YUV420P;
  ctx->time_base = {1, 60};
  REQUIRE(av_opt_set(ctx->priv_data, "tune", "zerolatency", 0) == 0);
  REQUIRE(av_opt_set(ctx->priv_data, "profile", "baseline", 0) == 0);
  REQUIRE(avcodec_open2(ctx.get(), encoder, nullptr) == 0);
  REQUIRE(av_frame_get_buffer(frame.get(), 0) == 0);
  for (int y = 0; y < frame->height; ++y)
    std::memset(frame->data[0] + y * frame->linesize[0], y < height / 2 ? 235 : 16,
                static_cast<std::size_t>(width));
  for (int i : {1, 2})
    std::memset(frame->data[i], 128, static_cast<std::size_t>(frame->linesize[i] * height / 2));
  REQUIRE(avcodec_send_frame(ctx.get(), frame.get()) == 0);
  REQUIRE(avcodec_receive_packet(ctx.get(), packet.get()) == 0);
  return {packet->data, packet->data + packet->size};
}

struct Sender {
  std::vector<std::uint8_t> packet = make_picture();
  PhoneCapture::Wake wake{};
  std::uintptr_t context{};
  std::atomic_int next{}, reads{};
  testsupport::TestNotification consumed;
  PhoneView requested{};
  PhoneView transmitted{};

  void send(int value) {
    next = value;
    wake(context);
  }
};

Sender* sender{};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(mmltk_phone_open, decltype(mmltk_phone_open));
MMLTK_DECLARE_TEST_WRAP(mmltk_phone_close, decltype(mmltk_phone_close));
MMLTK_DECLARE_TEST_WRAP(mmltk_phone_resync, decltype(mmltk_phone_resync));
MMLTK_DECLARE_TEST_WRAP(mmltk_phone_view, decltype(mmltk_phone_view));
MMLTK_DECLARE_TEST_WRAP(mmltk_phone_read, decltype(mmltk_phone_read));

extern "C" void* __wrap_mmltk_phone_open(PhoneCapture::Wake wake, std::uintptr_t context,
                                         char* link, char* fingerprint) {
  if (!sender)
    return __real_mmltk_phone_open(wake, context, link, fingerprint);
  std::memset(fingerprint, 'A', kPhoneFingerprintCapacity - 1);
  fingerprint[kPhoneFingerprintCapacity - 1] = '\0';
  std::strcpy(link, "https://192.168.1.2:8443/phone#01234567");
  sender->wake = wake;
  sender->context = context;
  return sender;
}

extern "C" void __wrap_mmltk_phone_close(void* handle) {
  if (handle != sender)
    __real_mmltk_phone_close(handle);
}

extern "C" void __wrap_mmltk_phone_resync(void* handle) {
  if (handle != sender)
    __real_mmltk_phone_resync(handle);
}

extern "C" void __wrap_mmltk_phone_view(void* handle, const PhoneView* view) {
  if (handle != sender)
    return __real_mmltk_phone_view(handle, view);
  sender->requested = *view;
}

extern "C" int __wrap_mmltk_phone_read(void* handle, std::uint8_t* out, std::size_t capacity,
                                       PhoneInfo* info) {
  if (handle != sender)
    return __real_mmltk_phone_read(handle, out, capacity, info);
  const auto next = sender->next.exchange(0);
  if (next <= 0)
    return next;
  if (sender->packet.size() > capacity)
    return -2;
  std::memcpy(out, sender->packet.data(), sender->packet.size());
  *info = {.rotation = 1, .fps = 60, .restart = 1, .view = sender->transmitted};
  ++sender->reads;
  sender->consumed.notify();
  return static_cast<int>(sender->packet.size());
}

TEST_CASE("Phone reports an unavailable data directory before opening a listener",
          "[live][phone]") {
  testsupport::ScopedEnvironmentVariable unset("MMLTK_PHONE_DIR");
  char output[kPhoneMessageCapacity]{}, fingerprint[kPhoneFingerprintCapacity]{};
  auto* receiver = __real_mmltk_phone_open([](std::uintptr_t) noexcept {}, 0, output, fingerprint);
  REQUIRE(receiver == nullptr);
  CHECK(std::string_view(output).contains("Phone data directory"));
}

TEST_CASE("Live decodes a rotated Phone IDR on the GPU and reopens after loss",
          "[live][cuda][phone]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Sender fixture;
  sender = &fixture;
  testsupport::ScopedTestCleanup reset([] { sender = nullptr; });
  LiveDataPlaneConfig config;
  config.source = LiveSource::Phone;
  config.output_capacity = {96, 160};
  config.capture.cuda_device_index = 0;
  config.resource_worker = {sender, 1, [](const void*, std::uintptr_t) noexcept { return true; },
                            [](const void*, std::uintptr_t) noexcept { return true; }};
  testsupport::TestNotification changed;
  LiveMediaDataPlane plane(config);
  plane.set_revision_listener({&changed, &testsupport::TestNotification::Notify});
  const auto started = plane.start();
  INFO(started.status.message);
  REQUIRE(started.running());
  testsupport::ScopedTestCleanup stop([&] { static_cast<void>(plane.stop()); });
  REQUIRE(plane.capture_facts().phone_pairing.ends_with("#01234567"));
  CHECK(plane.capture_facts().phone_fingerprint == std::string(64, 'A'));
  for (int i = 0; i < 2; ++i) {
    fixture.send(1);
    LiveCompositeOutputLease output;
    const auto ready = changed.Wait(
        [&] {
          auto revision = plane.newest_revision();
          return revision && plane.try_acquire_output(*revision, &output);
        },
        5s);
    INFO(plane.first_failure().message);
    REQUIRE(ready);
    const auto& view = output.view();
    CHECK_FALSE(view.capture.preview);
    CHECK(view.capture.source == LiveSource::Phone);
    CHECK(plane.capture_facts().phone_encoded == VisualExtent{192, 320});
    CHECK(plane.capture_facts().phone_pairing.empty());
    CHECK(plane.capture_facts().phone_fingerprint.empty());
    CHECK(plane.capture_facts().cadence.source == capture::SourceRate{60, 1});
    REQUIRE(VisualExtent{view.width, view.height} == config.output_capacity);
    std::array<std::uint8_t, 96 * 4> line{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(line.data(), reinterpret_cast<const void*>(view.clean),
                                  line.size(), cudaMemcpyDeviceToHost));
    CHECK(line[16] < 10);
    CHECK(line[90 * 4] > 245);
    const auto first = output.frame_revision().revision;
    std::move(output).Complete();
    if (i == 1) {
      // This crop is wholly in the dark half of the full frame. A second
      // application of it to the sender's picture would lose the white edge.
      const auto identity = plane.capture_facts().identity;
      const VisualRegion crop{4, 24, 40, 96};
      REQUIRE(plane.edit(BeginLiveCrop{}).ok());
      REQUIRE(plane.edit(LiveCrop{identity, {crop}}).ok());
      CHECK(fixture.requested == PhoneView{config.output_capacity, crop});
      fixture.transmitted = fixture.requested;
      fixture.packet = make_picture(96, 40);
      fixture.send(1);
      REQUIRE(changed.Wait(
          [&] {
            auto revision = plane.newest_revision();
            return revision && revision->revision > first &&
                   plane.try_acquire_output(*revision, &output);
          },
          5s));
      CHECK(output.view().capture.identity == identity);
      CHECK(output.view().capture.source_extent == config.output_capacity);
      CHECK(output.view().capture.sampled == crop);
      CHECK(plane.capture_facts().phone_encoded == VisualExtent{40, 96});
      MMLTK_REQUIRE_CUDA(cudaMemcpy(line.data(), reinterpret_cast<const void*>(output.view().clean),
                                    40 * 4, cudaMemcpyDeviceToHost));
      CHECK(line[16] < 10);
      CHECK(line[35 * 4] > 245);
      std::move(output).Complete();
      REQUIRE(plane.edit(BeginLiveCrop{}).ok());
      CHECK(fixture.requested == PhoneView{});
      REQUIRE(plane.edit(CancelLiveCrop{}).ok());
      CHECK(fixture.requested.crop == crop);
      REQUIRE(plane.edit(UndoLiveCrop{identity}).ok());
      CHECK(fixture.requested == PhoneView{});
    }
    fixture.send(-1);
    REQUIRE(changed.Wait(
        [&] { return plane.capture_facts().mode == LiveCaptureMode::WaitingForSource; }, 5s));
    CHECK(plane.capture_facts().phone_pairing.ends_with("#01234567"));
    CHECK(plane.capture_facts().phone_fingerprint.size() == 64);
  }
  CHECK(plane.stop().ok());
  CHECK(plane.capture_facts().phone_pairing.empty());
  CHECK(plane.capture_facts().phone_fingerprint.empty());
}

TEST_CASE("Phone keeps draining while a Live reader is stalled and publishes the newest picture",
          "[live][cuda][phone]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Sender fixture;
  sender = &fixture;
  testsupport::ScopedTestCleanup reset([] { sender = nullptr; });
  testsupport::TestGate stall("stalled history reader");
  LiveDataPlaneConfig config;
  config.source = LiveSource::Phone;
  config.output_capacity = {192, 320};
  config.capture.cuda_device_index = 0;
  config.resource_worker = {sender, 1, [](const void*, std::uintptr_t) noexcept { return true; },
                            [](const void*, std::uintptr_t) noexcept { return true; }};
  config.history_reader = &stall;
  config.history_inserted =
      testsupport::TestGate::WaitCallback<true, LiveFrameId, LiveGeometryIdentity>;
  testsupport::TestNotification changed;
  LiveMediaDataPlane plane(config);
  plane.set_revision_listener({&changed, &testsupport::TestNotification::Notify});
  REQUIRE(plane.start().running());
  testsupport::ScopedTestCleanup stop([&] {
    stall.Release();
    static_cast<void>(plane.stop());
  });
  fixture.send(1);
  REQUIRE(stall.WaitEntered(5s));
  CHECK_FALSE(plane.newest_revision());
  for (int i = 2; i <= 20; ++i) {
    fixture.send(1);
    REQUIRE(fixture.consumed.Wait([&] { return fixture.reads == i; }, 2s));
  }
  stall.Release();
  REQUIRE(changed.Wait(
      [&] {
        auto revision = plane.newest_revision();
        return revision && revision->frame.sequence == 20;
      },
      5s));
  LiveCompositeOutputLease held;
  REQUIRE(plane.try_acquire_output(*plane.newest_revision(), &held));
  fixture.send(1);
  REQUIRE(changed.Wait(
      [&] {
        auto revision = plane.newest_revision();
        return revision && revision->frame.sequence == 21;
      },
      5s));
  CHECK(held.frame_revision().frame.sequence == 20);
  std::move(held).Complete();
  CHECK(plane.stop().ok());
}
}  // namespace mmltk::backend::media::live
