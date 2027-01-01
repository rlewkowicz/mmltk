#pragma once
#include "backend/media/live/live_analysis_measurement.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/subprocess_test_utils.hpp"
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <cstdint>
#include <utility>
#include <string>
#include <vector>

namespace mmltk::backend::media::live::test_support {
inline bool in_measurement_child() noexcept {
  return std::getenv("MMLTK_TEST_LIVE_MEASUREMENT_CHILD") != nullptr;
}

// The producer caches its first mapping decision. Start the normal test entry point
// in a fresh process with private files, even when the surrounding suite used no probe.
inline testsupport::SubprocessResult run_measurement_child(std::string test,
                                                           std::string section = {},
                                                           bool enabled = true) {
  testsupport::ScopedTempDir directory("live-measurement");
  const auto path = directory / "samples";
  if (enabled) {
    const auto write = [&]<class M>(const std::unique_ptr<M>& record) {
      testsupport::write_binary_file(
          path.native() + M::suffix,
          {reinterpret_cast<const std::uint8_t*>(record.get()), sizeof(M)});
    };
    auto base = std::make_unique<performance::LiveMeasurement>();
    base->windows[0].begin_ns = 1;
    base->windows[0].end_ns = std::numeric_limits<std::uint64_t>::max();
    base->windows[0].instrumented = true;
    base->published = base->selected = 1;
    write(base);
    write(std::make_unique<performance::AnalysisMeasurement>());
  }
  std::vector<std::string> command{
    "env", "MMLTK_TEST_LIVE_MEASUREMENT_CHILD=1",
    "MMLTK_LIVE_MEASUREMENT=" + (enabled ? path.string() : std::string{}),
    std::filesystem::canonical("/proc/self/exe").string(), std::move(test)};
  if (!section.empty()) {
    command.push_back("--section");
    command.push_back(std::move(section));
  }
  return testsupport::run_subprocess_capture_output(command);
}
}  // namespace mmltk::backend::media::live::test_support
