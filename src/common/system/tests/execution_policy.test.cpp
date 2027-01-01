#include "numa_topology_test_support.h"
#include "common/system/cpu_partition.h"
#include "common/system/execution_policy.h"
#include "common/system/cpu_affinity.h"
#include "denied_syscall.h"
#include "test_support/process/execution_policy_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <sys/syscall.h>
#include <linux/ioprio.h>
#include <sched.h>
#include <system_error>
#include <algorithm>
#include <array>
#include <cerrno>
#include <new>
#include <stdexcept>
#include <vector>
#include <thread>
#include <limits>
#include "common/concurrency/worker_pool.h"

namespace {
using namespace mmltk::common::system;

bool same_policy(const ExecutionPolicySnapshot& left, const ExecutionPolicySnapshot& right) {
  return left.affinity == right.affinity && left.memory_policy.mode == right.memory_policy.mode &&
         left.memory_policy.mask == right.memory_policy.mask &&
         left.nice_value == right.nice_value && left.scheduler_policy == right.scheduler_policy &&
         left.scheduler_priority == right.scheduler_priority && left.io_class == right.io_class &&
         left.io_priority_data == right.io_priority_data && left.thread_name == right.thread_name;
}

NumaTopology topology() {
  return {.permitted_cpus = {2, 7, 19, 31, 42},
          .permitted_nodes = {0, 3},
          .cpus = {{2, 0, 0, 0}, {7, 0, 0, 0}, {19, 0, 0, 1}, {31, 3, 1, 0}, {42, 3, 1, 1}},
          .nodes = {{0, 4096}, {3, 8192}}};
}

TEST_CASE("GPU placement honors sparse node IDs, SMT and explicit eligibility",
          "[common][system][topology]") {
  auto facts = topology();
  CHECK(resolve_placement(facts, 0).cpus == std::vector<int>{2, 19, 7});
  CHECK(resolve_placement(facts, 3).cpus == std::vector<int>{31, 42});
  CHECK(performance_core_cpus(facts, facts.permitted_cpus) == std::vector<int>{42});
  facts.performance_cpus = {2, 7};
  CHECK(performance_core_cpus(facts, facts.permitted_cpus) == std::vector<int>{2, 7});
  auto other = resolve_placement(facts, 0);
  exclude_reserved_cpus(other, performance_core_cpus(facts, other.cpus));
  CHECK(other.cpus == std::vector<int>{19});
  other.cpus = {7, 2};
  exclude_reserved_cpus(other, performance_core_cpus(facts, other.cpus));
  CHECK(other.cpus == std::vector<int>{7, 2});
  CHECK(performance_core_cpus(facts, std::vector<int>{19, 31}) == std::vector<int>{31});
  CHECK_THROWS_AS(performance_core_cpus(facts, {}), std::invalid_argument);
  CHECK(performance_core_cpus(facts, std::vector<int>{7}) == std::vector<int>{7});
  CHECK_THROWS_AS(resolve_placement(facts, -1), std::invalid_argument);
  CHECK(resolve_placement(facts, -1, 3).numa_node == 3);
  CHECK_THROWS_AS(resolve_placement(facts, 0, 3), std::invalid_argument);
  CHECK_THROWS_AS(resolve_placement(facts, 0, -2), std::invalid_argument);
  const std::vector<int> eligibility{7, 31};
  CHECK(resolve_placement(facts, 0, -1, eligibility).cpus == std::vector<int>{7});
  facts.permitted_cpus = {31};
  CHECK_THROWS_AS(resolve_placement(facts, 0), std::invalid_argument);
  facts.permitted_nodes = {0};
  CHECK_THROWS_AS(resolve_placement(facts, 3), std::invalid_argument);
}

TEST_CASE("Only genuinely single-node machines resolve unknown GPU locality automatically",
          "[common][system][topology]") {
  auto facts = topology();
  facts.nodes.resize(1);
  CHECK(resolve_placement(facts, -1).numa_node == 0);
  facts.nodes[0].bytes = 0;
  CHECK_THROWS_AS(resolve_placement(facts, -1), std::invalid_argument);
}

TEST_CASE("Scoped boundary verifies effective placement and restores caller policy",
          "[common][system][policy]") {
  const auto facts = NumaTopology::Capture();
  const auto selected = mmltk::common::system::test_support::first_permitted_cpu(facts);
  const auto cpu = selected.cpu;
  const auto node = selected.node;
  const auto before = capture_execution_policy_snapshot();
  int realtime = 0;
  SECTION("Ordinary worker") {
  }
  SECTION("Real-time capture worker") {
    realtime = 10;
  }
  {
    ScopedExecutionPolicy policy({{cpu}, {}, 0, node, -10, true, realtime});
    const auto active = capture_execution_policy_snapshot();
    CHECK(active.affinity == std::vector<int>{cpu});
    CHECK(active.numa_node == node);
    CHECK(active.nice_value <= -10);
    CHECK(active.scheduler_policy == (realtime ? SCHED_RR : SCHED_OTHER));
    CHECK(active.scheduler_priority == realtime);
    CHECK(active.io_class == IOPRIO_CLASS_BE);
    CHECK(active.io_priority_data == 0);
  }
  const auto after = capture_execution_policy_snapshot();
  mmltk::testsupport::check_execution_policy_restored(after, before);
}

TEST_CASE("Denied priority and NUMA policy fail required worker startup",
          "[common][system][policy]") {
  for (const int call :
       {SYS_setpriority, SYS_set_mempolicy, SYS_ioprio_set, SYS_sched_setscheduler}) {
    CHECK(test_support::with_denied_syscall(call, [] {
            const auto facts = NumaTopology::Capture();
            const auto selected = mmltk::common::system::test_support::first_permitted_cpu(facts);
            const auto cpu = selected.cpu;
            const auto node = selected.node;
            try {
              (void)apply_worker_execution_policy({{cpu}, {}, 0, node, -10, true});
            } catch (const std::system_error& error) {
              return error.code().value() == EPERM;
            }
            return false;
          }) == 0);
  }
}

TEST_CASE("Device-local group scopes preserve helper affinity and restore the caller",
          "[common][system][policy]") {
  const auto facts = NumaTopology::Capture();
  const auto selected = test_support::first_permitted_cpu(facts);
  auto group = resolve_placement(facts, selected.node).cpus;
  std::ranges::sort(group);
  const auto before = capture_execution_policy_snapshot();
  ExecutionPolicySnapshot inherited;
  std::exception_ptr failure;
  {
    ScopedExecutionPolicy scope({.cpu_affinity = group,
                                 .thread_name = {},
                                 .numa_node = selected.node,
                                 .storage_worker = false,
                                 .affinity_scope = ExecutionPolicyRequest::AffinityScope::Group});
    CHECK(capture_execution_policy_snapshot().affinity == group);
    std::thread helper([&] {
      try {
        inherited = capture_execution_policy_snapshot();
      } catch (...) {
        failure = std::current_exception();
      }
    });
    helper.join();
  }
  REQUIRE_FALSE(failure);
  CHECK(inherited.affinity == group);
  CHECK(inherited.numa_node == selected.node);
  CHECK(same_policy(before, capture_execution_policy_snapshot()));
  {
    ScopedExecutionPolicy worker({group, {}, group.size() - 1U, selected.node, -10, false});
    CHECK(capture_execution_policy_snapshot().affinity == std::vector<int>{group.back()});
  }
  CHECK(same_policy(before, capture_execution_policy_snapshot()));
  group.push_back(-1);
  CHECK_THROWS_AS(
      PreparedExecutionPolicy({.cpu_affinity = group,
                               .thread_name = {},
                               .affinity_scope = ExecutionPolicyRequest::AffinityScope::Group}),
      std::invalid_argument);
  CHECK(same_policy(before, capture_execution_policy_snapshot()));
}

TEST_CASE("Dynamic CPU masks separate requested IDs from word capacity",
          "[common][system][policy]") {
  CpuAffinity mask(4097);
  CHECK(mask.count() == 0);
  CHECK(mask.cpus().empty());
  CHECK(mask.capacity() > 4097U);
  mask.assign(std::array{4096, 2, 1024, 2});
  CHECK(mask.count() == 3U);
  CHECK(mask.cpus() == std::vector<int>{2, 1024, 4096});
  CHECK_THROWS_AS(mask.assign(std::array{4097}), std::invalid_argument);
  CHECK_THROWS_AS(mask.assign(std::array{-1}), std::invalid_argument);
  CHECK_THROWS_AS(set_thread_affinity({}), std::invalid_argument);
  CHECK_THROWS_AS(CpuAffinity(std::numeric_limits<std::size_t>::max()), std::bad_alloc);
  mask.assign({});
  CHECK(mask.count() == 0);
  const auto original = allowed_cpu_set();
  auto captured = CpuAffinity::capture(1);
  CHECK(captured.count() == original.size());
  CHECK(captured.cpus() == original);
  CpuAffinity observed(captured.capacity());
  REQUIRE(observed.try_capture() == 0);
  CHECK(observed == captured);
  CHECK(observed.cpus() == original);
}

TEST_CASE("Affinity discovery and assignment denial preserve the original caller",
          "[common][system][policy]") {
  CHECK(test_support::with_denied_syscall(SYS_sched_getaffinity, [] {
          CpuAffinity observed(CPU_SETSIZE);
          if (observed.try_capture() != EPERM)
            return false;
          try {
            (void)allowed_cpu_set();
          } catch (const std::system_error& error) {
            return error.code().value() == EPERM;
          }
          return false;
        }) == 0);
  CHECK(test_support::with_denied_syscall(SYS_sched_setaffinity, [] {
          const auto before = capture_execution_policy_snapshot();
          PreparedExecutionPolicy prepared({{before.affinity.front()}, "denied-affinity"});
          try {
            ScopedExecutionPolicy scope(prepared);
          } catch (const std::system_error& error) {
            return error.code().value() == EPERM &&
                   same_policy(before, capture_execution_policy_snapshot());
          }
          return false;
        }) == 0);
}

TEST_CASE("Prepared scopes recapture each caller and restore across serial reuse",
          "[common][system][policy]") {
  const auto selected = test_support::first_permitted_cpu(NumaTopology::Capture());
  PreparedExecutionPolicy prepared(
      {{selected.cpu}, "prepared-active", 0, selected.node, -10, true});
  const auto original = capture_execution_policy_snapshot();
  bool restored = false;
  std::thread caller([&] {
    try {
      set_thread_name("prepared-caller");
      set_thread_affinity({original.affinity.back(), original.affinity.back()});
      const auto before = capture_execution_policy_snapshot();
      restored = true;
      for (unsigned i = 0; i < 4; ++i) {
        {
          ScopedExecutionPolicy scope(prepared);
          const auto active = capture_execution_policy_snapshot();
          restored = restored && active.affinity == std::vector<int>{selected.cpu} &&
                     active.numa_node == selected.node && active.thread_name == "prepared-active";
        }
        restored = restored && same_policy(before, capture_execution_policy_snapshot());
      }
    } catch (...) {
      restored = false;
    }
  });
  caller.join();
  CHECK(restored);
  CHECK(same_policy(original, capture_execution_policy_snapshot()));
  {
    ScopedExecutionPolicy scope(prepared);
    CHECK_THROWS_AS(ScopedExecutionPolicy(prepared), std::logic_error);
  }
  CHECK(same_policy(original, capture_execution_policy_snapshot()));
}

TEST_CASE("Prepared scopes remain reusable after partial policy failure",
          "[common][system][policy]") {
  CHECK(test_support::with_denied_syscall(SYS_ioprio_set, [] {
          const auto selected = test_support::first_permitted_cpu(NumaTopology::Capture());
          PreparedExecutionPolicy prepared(
              {{selected.cpu}, "prepared-denied", 0, selected.node, -10, true});
          const auto before = capture_execution_policy_snapshot();
          for (unsigned i = 0; i < 3; ++i) {
            try {
              ScopedExecutionPolicy scope(prepared);
              return false;
            } catch (const std::system_error& error) {
              if (error.code().value() != EPERM ||
                  !same_policy(before, capture_execution_policy_snapshot()))
                return false;
            }
          }
          return true;
        }) == 0);
}
}  // namespace

TEST_CASE("Synchronous policy failure restores every policy already changed",
          "[common][system][policy]") {
  CHECK(mmltk::common::system::test_support::with_denied_syscall(SYS_ioprio_set, [] {
          using namespace mmltk::common::system;
          const auto before = capture_execution_policy_snapshot();
          const auto topology = NumaTopology::Capture();
          const auto selected = mmltk::common::system::test_support::first_permitted_cpu(topology);
          const auto cpu = selected.cpu;
          const auto node = selected.node;
          try {
            ScopedExecutionPolicy scope({{cpu}, "denied-scope", 0, node, -10, true});
          } catch (const std::system_error&) {
            const auto after = capture_execution_policy_snapshot();
            return after.affinity == before.affinity && after.nice_value == before.nice_value &&
                   after.memory_policy.mode == before.memory_policy.mode &&
                   after.memory_policy.mask == before.memory_policy.mask &&
                   after.thread_name == before.thread_name;
          }
          return false;
        }) == 0);
}

TEST_CASE("Policy denial rolls back partially constructed worker pools",
          "[common][system][policy]") {
  CHECK(mmltk::common::system::test_support::with_denied_syscall(SYS_setpriority, [] {
          try {
            mmltk::common::concurrency::WorkerPool workers(4);
          } catch (const std::system_error& error) {
            return error.code().value() == EPERM;
          }
          return false;
        }) == 0);
}

TEST_CASE("Isolated capture admits four complete local performance cores and leaves housekeeping",
          "[common][system][topology]") {
  using namespace mmltk::common::system;
  NumaTopology machine{};
  machine.permitted_nodes = {0, 1};
  machine.nodes = {{0, 4096}, {1, 4096}};
  for (int core = 0; core < 8; ++core) {
    for (int cpu : {core, core + 8}) {
      machine.permitted_cpus.push_back(cpu);
      machine.cpus.push_back({cpu, core == 7 ? 1 : 0, 0, core});
      if (core != 6)
        machine.performance_cpus.push_back(cpu);
    }
  }
  auto local = resolve_placement(machine, 0);
  auto reservation = select_capture_cores(machine, local);
  CHECK(reservation.workers == std::array<int, 4>{5, 4, 3, 2});
  CHECK(reservation.reserved == std::vector<int>{2, 3, 4, 5, 10, 11, 12, 13});
  std::erase(local.cpus, 13);
  CHECK(select_capture_cores(machine, local).workers == std::array<int, 4>{4, 3, 2, 1});
  std::erase(machine.permitted_cpus, 12);
  CHECK(select_capture_cores(machine, local).workers == std::array<int, 4>{3, 2, 1, 0});
  std::erase(local.cpus, 11);
  CHECK_THROWS_AS(select_capture_cores(machine, local), std::invalid_argument);
  CHECK_THROWS_AS(select_capture_cores(machine, resolve_placement(machine, 1)),
                  std::invalid_argument);
  machine.verified_core_classes = false;
  CHECK_THROWS_AS(select_capture_cores(machine, resolve_placement(machine, 0)),
                  std::invalid_argument);
}

TEST_CASE("Locked NUMA verification covers unaligned first and partial last pages",
          "[common][system][topology]") {
  using namespace mmltk::common::system;
  const auto topology = NumaTopology::Capture();
  REQUIRE_FALSE(topology.permitted_nodes.empty());
  const auto node = topology.permitted_nodes.front();
  const auto page = host_page_size();
  NumaMemory storage(node, NumaMemory::Lock::Pages);
  auto bytes = storage.ensure_storage(2 * page);
  REQUIRE_NOTHROW(verify_locked_numa_pages(bytes.data() + 1, page, node));
  REQUIRE_NOTHROW(verify_locked_numa_pages(bytes.data() + page - 1, 2, node));
  CHECK_THROWS_AS(
      verify_locked_numa_pages(bytes.data() + 1, std::numeric_limits<std::size_t>::max(), node),
      std::invalid_argument);
}
