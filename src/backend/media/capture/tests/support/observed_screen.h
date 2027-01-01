#pragma once
#include "backend/media/capture/screen_capture_session.h"
#include "screen_capture_fixture.h"
#include <chrono>
#include <cstdint>
#include <drm_fourcc.h>
#include <format>
#include "test_support/async/async_test_utils.hpp"
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

namespace mmltk::backend::media::capture::test_support {
class ObservedScreen final {
  mmltk::testsupport::TestNotification changed_;
  const ScreenCaptureFixture& fixture_;

public:
  ScreenCaptureSession source;

  explicit ObservedScreen(const ScreenCaptureFixture& fixture,
                          std::vector<ScreenDmaFormat> formats = {}, std::stop_token token = {})
      : fixture_(fixture),
        source({.dma_formats = std::move(formats),
                .changed = [this] { mmltk::testsupport::TestNotification::Notify(&changed_); },
                .bus_address = fixture.bus_address()},
               token) {}

  template <class Predicate>
  void wait(Predicate predicate) {
    if (!changed_.Wait(std::move(predicate), std::chrono::seconds(8))) {
      const auto facts = fixture_.observations();
      throw std::runtime_error(
          std::format("screen event timeout: producer registered={} streaming={} allocations={} "
                      "published={} error={}",
                      facts.producer_registered, facts.producer_streaming, facts.allocations,
                      facts.published, facts.producer_error));
    }
  }

  ScreenFrameLease frame(std::uint64_t previous_generation = 0) {
    ScreenFrameLease lease;
    wait([&] {
      if (auto terminal = source.terminal())
        throw std::runtime_error(terminal->message);
      auto current = source.acquire();
      if (!current || current.frame().geometry.identity.generation <= previous_generation)
        return false;
      lease = std::move(current);
      return true;
    });
    return lease;
  }

  Status terminal() {
    wait([this] { return source.terminal().has_value(); });
    return *source.terminal();
  }
};

struct NegotiatingScreen final {
  ScreenCaptureFixture fixture{{.pattern = {.width = 16,
                                            .height = 12,
                                            .offers = FixtureFormats::NegotiationOnly,
                                            .select_modifier = true}}};
  ObservedScreen source{
    fixture,
    {{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID}, {DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_INVALID}}};
};
}  // namespace mmltk::backend::media::capture::test_support
