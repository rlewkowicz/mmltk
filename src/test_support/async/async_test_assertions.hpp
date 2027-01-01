#pragma once
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#define MMLTK_EXPECT_PENDING(assertion, result) \
  assertion((result).wait_for(::std::chrono::seconds{0}) == ::std::future_status::timeout)
// Only get() may satisfy the expected exception. Abort at the caller on a
// missed deadline so its release guards run before any borrowed state is read.
#define MMLTK_EXPECT_FUTURE_FAILURE(assertion, result, context, timeout, ...) \
  do {                                                                        \
    auto& mmltk_future = (result);                                            \
    INFO(context);                                                            \
    REQUIRE(mmltk_future.wait_for(timeout) == ::std::future_status::ready);   \
    assertion(mmltk_future.get() __VA_OPT__(, ) __VA_ARGS__);                 \
  } while (false)
