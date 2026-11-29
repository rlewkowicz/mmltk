#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include "src/backend/media/capture/tests/support/screen_capture_fixture.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <utility>
namespace mmltk::backend::media::capture::test_support {
class ObservedScreen final {
 std::mutex mutex_;
 std::condition_variable changed_;

public:
 ScreenCaptureSession source;
 explicit ObservedScreen(const ScreenCaptureFixture& fixture, std::vector<ScreenDmaFormat> formats = {}, std::stop_token token = {})
     : source({.dma_formats = std::move(formats),
               .changed =
                [this] {
                 std::lock_guard lock(mutex_);
                 changed_.notify_all();
                },
               .bus_address = fixture.bus_address()},
        token) {}
 template <class Predicate>
 void wait(Predicate predicate) {
  std::unique_lock lock(mutex_);
  if (!changed_.wait_for(lock, std::chrono::seconds(8), std::move(predicate))) throw std::runtime_error("screen event timeout");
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
