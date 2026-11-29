#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include "src/backend/media/capture/tests/support/screen_capture_fixture.h"
#include <chrono>
#include "src/test_support/async_test_utils.hpp"
#include <stdexcept>
#include <utility>
namespace mmltk::backend::media::capture::test_support {
class ObservedScreen final {
 mmltk::testsupport::TestNotification changed_;

public:
 ScreenCaptureSession source;
 explicit ObservedScreen(const ScreenCaptureFixture& fixture, std::vector<ScreenDmaFormat> formats = {}, std::stop_token token = {})
     : source({.dma_formats = std::move(formats), .changed = [this] { mmltk::testsupport::TestNotification::Notify(&changed_); }, .bus_address = fixture.bus_address()}, token) {}
 template <class Predicate>
 void wait(Predicate predicate) {
  if (!changed_.Wait(std::move(predicate), std::chrono::seconds(8))) throw std::runtime_error("screen event timeout");
 }
 ScreenFrameLease frame(std::uint64_t previous_generation = 0) {
  ScreenFrameLease lease;
  wait([&] {
   if (auto terminal = source.terminal()) throw std::runtime_error(terminal->message);
   auto current = source.acquire();
   if (!current || current.frame().geometry.identity.generation <= previous_generation) return false;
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
}  // namespace mmltk::backend::media::capture::test_support
