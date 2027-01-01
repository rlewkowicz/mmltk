#include "common/system/numa_memory.h"
#include "common/system/numa_topology.h"
#include "denied_syscall.h"
#include <catch2/catch_test_macros.hpp>
#include <numaif.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <cerrno>
#include <limits>
#include <algorithm>
#include <vector>
#include <system_error>
#include <fstream>
#include <sstream>
#include <string>

namespace {
using namespace mmltk::common::system;

TEST_CASE("Owned local pages keep high-water storage and verify placement",
          "[common][system][numa-memory]") {
  const auto facts = NumaTopology::Capture();
  NumaMemory memory(facts.permitted_nodes.front());
  CHECK(memory.data() == nullptr);
  memory.ensure_bytes(0);
  CHECK(memory.data() == nullptr);
  const auto local = std::ranges::find(facts.nodes, memory.node(), &MemoryNode::node);
  REQUIRE(local != facts.nodes.end());
  CHECK_THROWS_AS(memory.ensure_bytes(local->bytes + host_page_size()), std::bad_alloc);
  CHECK(memory.data() == nullptr);
  memory.ensure_bytes(17);
  auto* first = memory.data();
  REQUIRE(first);
  CHECK(memory.capacity_bytes() == host_page_size());
  memory.ensure_bytes(16);
  CHECK(memory.data() == first);
  memory.verify();
  memory.ensure_bytes(host_page_size() + 1);
  CHECK(memory.capacity_bytes() == host_page_size() * 2);
  memory.verify();
  const auto stable = memory.data();
  CHECK_THROWS_AS(memory.ensure_bytes(std::numeric_limits<std::size_t>::max()), std::bad_alloc);
  CHECK(memory.data() == stable);
  NumaMemory moved(std::move(memory));
  CHECK(memory.data() == nullptr);
  CHECK(moved.data() == stable);
  moved.verify();
}

TEST_CASE("Owned NUMA verification faults in a missing page and checks its actual node",
          "[common][system][numa-memory]") {
  const auto node = NumaTopology::Capture().permitted_nodes.front();
  const auto page = host_page_size();
  NumaMemory memory(node);
  const auto storage = memory.ensure_storage(2 * page);
  storage.front() = std::byte{42};
  auto* const missing = storage.data() + page;
  REQUIRE(::madvise(missing, page, MADV_DONTNEED) == 0);
  std::string failure;
  try {
    memory.verify();
  } catch (const std::runtime_error& error) {
    failure = error.what();
  }
  // Check residency before the independent query can fault in the page.
  // A discarded anonymous page can read as a shared zero page on another node.
  unsigned char resident{};
  REQUIRE(::mincore(missing, page, &resident) == 0);
  REQUIRE((resident & 1U) != 0);
  int actual = -1;
  REQUIRE(::get_mempolicy(&actual, nullptr, 0, missing, MPOL_F_NODE | MPOL_F_ADDR) == 0);
  if (actual == node) {
    CHECK(failure.empty());
  } else {
    CHECK(failure.contains("resident on NUMA node " + std::to_string(actual)));
  }
  CHECK(storage.front() == std::byte{42});
}

TEST_CASE(
    "Owned NUMA verification resolves only missing pages and reports the failing batch offset",
    "[common][system][numa-memory]") {
  const auto node = NumaTopology::Capture().permitted_nodes.front();
  const auto page = host_page_size();
  const auto offset = 257 * page;
  for (const auto lock : {NumaMemory::Lock::None, NumaMemory::Lock::Pages}) {
    NumaMemory memory(node, lock);
    const auto storage = memory.ensure_storage(offset + page);
    CHECK(test_support::with_denied_syscall(SYS_get_mempolicy, [&] {
            memory.verify();
            // Linux does not inherit mlock across fork, so the child can discard a
            // page in either ownership mode without disturbing the parent's mapping.
            if (::madvise(storage.data() + offset, page, MADV_DONTNEED) != 0)
              return false;
            try {
              memory.verify();
            } catch (const std::system_error& error) {
              const std::string message(error.what());
              return error.code().value() == EPERM && message.contains("get_mempolicy") &&
                     message.contains("byte " + std::to_string(offset) + " of " +
                                      std::to_string(storage.size())) &&
                     message.contains("NUMA node " + std::to_string(node)) &&
                     message.contains("errno " + std::to_string(EPERM));
            }
            return false;
          }) == 0);
    CHECK(memory.locked() == (lock == NumaMemory::Lock::Pages));
    memory.verify();
  }
}

TEST_CASE("Node-bound PMR backs reusable solver vectors and over-aligned objects",
          "[common][system][numa-memory]") {
  const auto facts = NumaTopology::Capture();
  auto lock = NumaMemory::Lock::None;
  SECTION("Ordinary CPU storage") {
  }
  SECTION("Resident temporal storage") {
    lock = NumaMemory::Lock::Pages;
  }
  NumaMemoryResource resource(facts.permitted_nodes.front(), lock);
  std::pmr::vector<double> values(&resource);
  values.reserve(257);
  values.resize(100);
  auto* first = values.data();
  values.clear();
  values.resize(256);
  CHECK(values.data() == first);
  if (lock == NumaMemory::Lock::Pages) {
    CHECK(::madvise(values.data(), host_page_size(), MADV_DONTNEED) == -1);
    CHECK(errno == EINVAL);
  }
  auto* aligned = resource.allocate(8, host_page_size() * 2);
  CHECK(reinterpret_cast<std::uintptr_t>(aligned) % (host_page_size() * 2) == 0);
  resource.deallocate(aligned, 8, host_page_size() * 2);
}

TEST_CASE("Denied binding prefault or page verification never publishes host storage",
          "[common][system][numa-memory]") {
  for (const int call : {SYS_mbind, SYS_madvise, SYS_move_pages}) {
    CHECK(test_support::with_denied_syscall(call, [] {
            NumaMemory memory(NumaTopology::Capture().permitted_nodes.front());
            try {
              memory.ensure_bytes(1);
            } catch (const std::system_error& error) {
              return error.code().value() == EPERM && !memory.data();
            }
            return false;
          }) == 0);
  }
}

TEST_CASE("Prepared memory policy capture reuses storage and validates permitted nodes",
          "[common][system][numa-memory]") {
  const auto facts = NumaTopology::Capture();
  const auto before = capture_memory_policy();
  auto captured = before;
  auto* const storage = captured.mask.data();
  const auto capacity = captured.mask.capacity();
  const auto desired = prepare_bound_memory_policy(facts.permitted_nodes.front());
  CHECK(bound_memory_node(desired) == facts.permitted_nodes.front());
  for (unsigned i = 0; i < 4; ++i) {
    capture_memory_policy(captured);
    CHECK(captured.mode == before.mode);
    CHECK(captured.mask == before.mask);
    CHECK(captured.mask.data() == storage);
    CHECK(captured.mask.capacity() == capacity);
  }
  CHECK_THROWS_AS(prepare_bound_memory_policy(-1), std::invalid_argument);
  CHECK_THROWS_AS(prepare_bound_memory_policy(std::numeric_limits<int>::max()),
                  std::invalid_argument);
  MemoryPolicy empty;
  CHECK_THROWS_AS(capture_memory_policy(empty), std::invalid_argument);
  CHECK(test_support::with_denied_syscall(SYS_get_mempolicy, [&] {
          try {
            capture_memory_policy(captured);
          } catch (const std::system_error& error) {
            if (error.code().value() != EPERM || captured.mask.data() != storage)
              return false;
            try {
              (void)prepare_bound_memory_policy(facts.permitted_nodes.front());
            } catch (const std::system_error& denied) {
              return denied.code().value() == EPERM;
            }
          }
          return false;
        }) == 0);
}
}  // namespace

TEST_CASE("Page-locked NUMA ownership is transactional and movable",
          "[common][system][numa-memory]") {
  using namespace mmltk::common::system;
  const auto node = NumaTopology::Capture().permitted_nodes.front();
  const auto locked_bytes = [] {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
      if (line.starts_with("VmLck:")) {
        std::istringstream input(line.substr(6));
        std::uint64_t kib = 0;
        input >> kib;
        return kib * 1024;
      }
    throw std::runtime_error("kernel did not expose locked memory accounting");
  };
  const auto before = locked_bytes();
  {
    NumaMemoryResource resource(node, NumaMemory::Lock::Pages);
    std::pmr::vector<double> values(&resource);
    values.resize(17);
    CHECK(locked_bytes() == before + host_page_size());
    const auto* address = values.data();
    CHECK(test_support::with_denied_syscall(SYS_mlock, [&] {
            const auto pinned = locked_bytes();  // Linux does not inherit mlock across fork.
            try {
              values.reserve(host_page_size());
            } catch (const std::system_error& error) {
              return error.code().value() == EPERM && values.data() == address &&
                     values.size() == 17 && locked_bytes() == pinned;
            }
            return false;
          }) == 0);
  }
  CHECK(locked_bytes() == before);
  NumaMemory memory(node, NumaMemory::Lock::Pages);
  memory.ensure_bytes(17);
  CHECK(locked_bytes() == before + host_page_size());
  REQUIRE(memory.locked());
  memory.verify();
  auto* const address = memory.data();
  NumaMemory moved(std::move(memory));
  CHECK_FALSE(memory.locked());
  CHECK(moved.locked());
  CHECK(moved.data() == address);
  CHECK(::madvise(moved.data(), moved.capacity_bytes(), MADV_DONTNEED) == -1);
  CHECK(errno == EINVAL);
  moved.verify();
  try {
    verify_locked_numa_pages(address, moved.capacity_bytes(), node + 1);
    FAIL("locked pages must be resident on the requested node");
  } catch (const std::runtime_error& error) {
    const std::string message(error.what());
    CHECK(message.contains("on NUMA node " + std::to_string(node + 1)));
    CHECK(message.contains("resident on NUMA node " + std::to_string(node)));
  }
  for (const int call : {SYS_mlock, SYS_move_pages})
    CHECK(test_support::with_denied_syscall(call, [&] {
            const auto pinned = locked_bytes(), capacity = moved.capacity_bytes();
            try {
              moved.ensure_bytes(capacity + 1);
            } catch (const std::system_error& error) {
              return error.code().value() == EPERM && moved.data() == address &&
                     moved.capacity_bytes() == capacity && moved.locked() &&
                     locked_bytes() == pinned;
            }
            return false;
          }) == 0);
  moved.reset();
  CHECK_FALSE(moved.locked());
  CHECK(moved.data() == nullptr);
  CHECK(locked_bytes() == before);
  CHECK(test_support::with_denied_syscall(SYS_mlock, [&] {
          NumaMemory denied(node, NumaMemory::Lock::Pages);
          try {
            denied.ensure_bytes(1);
          } catch (const std::system_error& error) {
            return error.code().value() == EPERM && denied.data() == nullptr &&
                   denied.capacity_bytes() == 0;
          }
          return false;
        }) == 0);
}
