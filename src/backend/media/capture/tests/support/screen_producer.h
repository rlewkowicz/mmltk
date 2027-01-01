#pragma once
#include "screen_capture_fixture.h"
#include "common/io/scoped_fd.h"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace mmltk::backend::media::capture::test_support {
class ScreenProducer final {
public:
  ScreenProducer(const std::filesystem::path& temporary, MonitorPattern);
  ~ScreenProducer();
  common::io::ScopedFd connect() const;
  unsigned node() const;
  std::uint64_t serial() const;
  void begin_measurement();
  int measurement_fd() const;
  ScreenProductionWindow finish_measurement();
  void change(MonitorPattern);
  void remove();
  void set_neutral(NeutralSignal);
  bool wait_for_retirement(int fd, std::chrono::milliseconds) const;
  void observe(ScreenFixtureObservations&) const;
  std::uint64_t submissions(int fd) const;
  bool wait_for_recycle(std::chrono::milliseconds) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture::test_support
