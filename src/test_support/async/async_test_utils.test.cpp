#include "async_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>

namespace mmltk::testsupport {
TEST_CASE("Test waits consume queued results before blocking or expiring", "[test-support]") {
  using Clock = std::chrono::steady_clock;
  const auto expired = Clock::time_point::min();
  const auto unexpected = [](auto) {
    FAIL("advanced a settled or expired wait");
  };
  CHECK(await_test_condition(expired, [] { return true; }, unexpected));
  CHECK_FALSE(await_test_condition(expired, [] { return false; }, unexpected));
  const auto failed = []() -> bool {
    throw std::runtime_error("terminal");
  };
  CHECK_THROWS_AS(await_test_condition(expired, failed, unexpected), std::runtime_error);
}

TEST_CASE("Test waits share one deadline and stop at the first completed result",
          "[test-support]") {
  const auto deadline = std::chrono::steady_clock::time_point::max();
  int wakes = 0;
  const auto advance = [&](auto until) {
    REQUIRE(until == deadline);
    REQUIRE(++wakes <= 2);
  };
  const bool settled = await_test_condition(deadline, [&] { return wakes == 2; }, advance);
  CHECK(settled);
  CHECK(wakes == 2);
  CHECK_THROWS_AS(
      await_test_condition(
          deadline, [] { return false; }, [](auto) { throw std::runtime_error("disconnected"); }),
      std::runtime_error);
}
}  // namespace mmltk::testsupport
