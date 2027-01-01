#pragma once
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include <catch2/catch_test_macros.hpp>
#define MMLTK_SKIP_IF_FEWER_CPUS(minimum, reason)                      \
  do {                                                                 \
    if (::mmltk::common::system::allowed_cpu_set().size() < (minimum)) \
      SKIP(reason);                                                    \
  } while (false)

namespace mmltk::testsupport {
inline void check_execution_policy_restored(
    const common::system::ExecutionPolicySnapshot& actual,
    const common::system::ExecutionPolicySnapshot& expected) {
  CHECK(actual.affinity == expected.affinity);
  CHECK(actual.memory_policy.mode == expected.memory_policy.mode);
  CHECK(actual.memory_policy.mask == expected.memory_policy.mask);
  CHECK(actual.nice_value == expected.nice_value);
  CHECK(actual.scheduler_policy == expected.scheduler_policy);
  CHECK(actual.scheduler_priority == expected.scheduler_priority);
  CHECK(actual.io_class == expected.io_class);
  CHECK(actual.io_priority_data == expected.io_priority_data);
}
}  // namespace mmltk::testsupport
