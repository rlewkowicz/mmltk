#include <catch2/catch_section_info.hpp>
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/interfaces/catch_interfaces_registry_hub.hpp>
#include <catch2/interfaces/catch_interfaces_testcase.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
import mmltk.common.logging.mmltk_logging;

namespace {
class TestProgressListener final : public Catch::EventListenerBase {
  using Clock = std::chrono::steady_clock;
  Clock::time_point started_;
  unsigned depth_{};

public:
  using EventListenerBase::EventListenerBase;

  void testCaseStarting(const Catch::TestCaseInfo& test_info) override {
    started_ = Clock::now();
    std::fprintf(stderr, "[ RUN      ] %s\n", test_info.name.c_str());
    std::fflush(stderr);
  }

  void sectionStarting(const Catch::SectionInfo& section) override {
    if (++depth_ != 2)
      return;
    std::fprintf(stderr, "[ SECTION  ] %s\n", section.name.c_str());
    std::fflush(stderr);
  }

  void sectionEnded(const Catch::SectionStats& section) override {
    if (depth_-- != 2)
      return;
    std::fprintf(stderr, "[ SECTION  ] %s finished in %.3f s\n", section.sectionInfo.name.c_str(),
                 section.durationInSeconds);
    std::fflush(stderr);
  }

  void testCaseEnded(const Catch::TestCaseStats& test_stats) override {
    const bool failed = test_stats.aborting || test_stats.totals.testCases.failed != 0U;
    const char* outcome = failed                                      ? "[  FAILED  ]"
                          : test_stats.totals.testCases.skipped != 0U ? "[  SKIPPED ]"
                                                                      : "[       OK ]";
    const auto duration = std::chrono::duration<double>(Clock::now() - started_);
    std::fprintf(stderr, "%s %s (%.3f s)\n", outcome, test_stats.testInfo->name.c_str(),
                 duration.count());
    std::fflush(stderr);
  }
};
}  // namespace
CATCH_REGISTER_LISTENER(TestProgressListener)

int main(int argc, char** argv) {
  try {
    const std::string app_name = argc > 0 && argv[0] != nullptr
                                     ? std::filesystem::path(argv[0]).filename().string()
                                     : std::string("mmltk_tests");
    const auto parsed = mmltk::common::logging::scan_cli_arguments(argc, argv);
    mmltk::common::logging::initialize(mmltk::common::logging::merge(
        mmltk::common::logging::config_from_env(app_name), parsed.overrides));
    std::vector<const char*> raw_args;
    raw_args.reserve(parsed.retained.size() + 1U);
    if (argc > 0 && argv[0])
      raw_args.push_back(argv[0]);
    for (const auto argument : parsed.retained)
      raw_args.push_back(argument.data());
    Catch::Session session;
    // Check the complete linked registry before Catch applies a case filter.
    // A filtered retry must still detect an incomplete executable.
    if (const char* required = std::getenv("MMLTK_REQUIRED_TEST_CASES")) {
      const auto& tests = Catch::getRegistryHub().getTestCaseRegistry().getAllTests();
      for (auto part : std::string_view(required) | std::views::split(',')) {
        const std::string_view name(part.begin(), part.end());
        if (std::ranges::none_of(
                tests, [&](const auto& test) { return test.getTestCaseInfo().name == name; }))
          throw std::runtime_error(app_name + " is missing required test case '" +
                                   std::string(name) + "'");
      }
    }
    return session.run(static_cast<int>(raw_args.size()), raw_args.data());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "catch main error: %s\n", error.what());
    return 1;
  }
}
