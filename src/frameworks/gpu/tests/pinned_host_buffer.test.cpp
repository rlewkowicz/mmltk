#include "pinned_host_fault.h"
#include "test_support/async/async_test_utils.hpp"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/cuda_custody_status.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "device_execution_fixture.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda.h>
#include <chrono>
#include <future>
#include <limits>
#include <cstddef>
#include <type_traits>
#include <vector>
#include "common/system/numa_memory.h"
#include "common/system/execution_policy.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"

namespace {
template <class Owner>
constexpr bool fixed_allocation_owner =
    std::is_nothrow_default_constructible_v<Owner> && !std::is_copy_constructible_v<Owner> &&
    !std::is_copy_assignable_v<Owner> && !std::is_move_constructible_v<Owner> &&
    !std::is_move_assignable_v<Owner>;

TEST_CASE("CUDA replacement commits capacity with the new handle and preserves failed releases",
          "[frameworks][gpu][allocation]") {
  namespace gpu = mmltk::frameworks::gpu;
  static_assert(fixed_allocation_owner<gpu::CudaHighWaterAllocation<void*>>);
  static_assert(fixed_allocation_owner<gpu::CudaHighWaterAllocation<unsigned>>);
  static_assert(gpu::cuda_shared_failure(CUDA_ERROR_INVALID_CONTEXT));
  static_assert(!gpu::cuda_custody_unproved(cudaErrorDeviceUninitialized));
  gpu::CudaHighWaterAllocation<unsigned> storage;
  std::size_t capacity{};
  unsigned allocations{};
  std::vector<unsigned> releases;
  releases.reserve(5U);
  cudaError_t allocation_status = cudaSuccess;
  cudaError_t release_status = cudaSuccess;
  const auto allocate = [&](unsigned& handle, std::size_t count) {
    ++allocations;
    if (allocation_status == cudaSuccess)
      handle = static_cast<unsigned>(count) + 1U;
    return allocation_status;
  };
  const auto release = [&](unsigned handle) {
    releases.push_back(handle);
    return release_status;
  };
  const auto replace = [&](std::size_t next) {
    return storage.Replace(capacity, next, allocate, release);
  };
  const auto initial = replace(8U);
  REQUIRE(initial.released());
  CHECK(initial.failed_stage == gpu::CudaReplacementStage::None);
  CHECK(storage.active() == 9U);
  CHECK(capacity == 8U);
  CHECK(releases.empty());
  SECTION("a refused allocation does not attempt release") {
    allocation_status = cudaErrorMemoryAllocation;
    const auto refused = replace(16U);
    CHECK(refused.failed_stage == gpu::CudaReplacementStage::Allocation);
    CHECK(refused.failure == cudaErrorMemoryAllocation);
    CHECK(storage.active() == 9U);
    CHECK(capacity == 8U);
    CHECK(releases.empty());
    CHECK(storage.replacement_available());
  }
  SECTION("a retryable promotion retains both identities and blocks replacement") {
    release_status = cudaErrorMemoryAllocation;
    const auto blocked = replace(16U);
    REQUIRE(blocked.failed_stage == gpu::CudaReplacementStage::Promotion);
    CHECK(blocked.failure == cudaErrorMemoryAllocation);
    CHECK(blocked.disposition == gpu::CudaFailureDisposition::Retryable);
    CHECK(storage.active() == 9U);
    CHECK(storage.pending_release() == 17U);
    CHECK(capacity == 8U);
    CHECK(replace(32U).failure == cudaErrorNotReady);
    CHECK(allocations == 2U);
    CHECK_FALSE(storage.RetryPending(release).released());
    CHECK(storage.pending_release() == 17U);
    release_status = cudaSuccess;
    REQUIRE(storage.RetryPending(release).released());
    REQUIRE(replace(32U).released());
    CHECK(storage.active() == 33U);
    CHECK(capacity == 32U);
    CHECK(releases == std::vector<unsigned>{9U, 17U, 17U, 9U});
  }
  SECTION("an unproved release leaves the candidate and incumbent under custody") {
    release_status = GENERATE(cudaErrorContextIsDestroyed, cudaErrorCudartUnloading);
    const auto unproved = replace(16U);
    CHECK(unproved.failed_stage == gpu::CudaReplacementStage::Promotion);
    CHECK(unproved.disposition == gpu::CudaFailureDisposition::Unproved);
    CHECK(storage.active() == 9U);
    CHECK(storage.candidate() == 17U);
    CHECK(storage.pending_release() == 0U);
    CHECK(capacity == 8U);
    CHECK_FALSE(storage.replacement_available());
    CHECK(replace(32U).failure == cudaErrorNotReady);
    CHECK(allocations == 2U);
    CHECK(releases == std::vector<unsigned>{9U});
    return;
  }
  SECTION("independent teardown retries only the failed identity") {
    release_status = GENERATE(cudaErrorMemoryAllocation, cudaErrorContextIsDestroyed);
    REQUIRE(replace(16U).failed_stage == gpu::CudaReplacementStage::Promotion);
    CHECK(capacity == 8U);
    const bool fail_active = GENERATE(false, true);
    release_status = fail_active ? cudaErrorNotReady : cudaSuccess;
    CHECK(storage.ReleaseActive(release).released() == !fail_active);
    release_status = fail_active ? cudaSuccess : cudaErrorNotReady;
    CHECK(storage.ReleaseReplacement(release).released() == fail_active);
    CHECK(storage.active() == (fail_active ? 9U : 0U));
    CHECK(storage.replacement_available() == fail_active);
    CHECK(releases == std::vector<unsigned>{9U, 9U, 17U});
    release_status = cudaSuccess;
    REQUIRE(storage.ReleaseAll(release).released());
    CHECK(releases == std::vector<unsigned>{9U, 9U, 17U, fail_active ? 9U : 17U});
  }
  SECTION("pending releases retire before the incumbent") {
    release_status = cudaErrorMemoryAllocation;
    REQUIRE(replace(16U).failed_stage == gpu::CudaReplacementStage::Promotion);
    CHECK_FALSE(storage.ReleaseAll(release).released());
    CHECK(releases == std::vector<unsigned>{9U, 17U});
    CHECK(storage.active() == 9U);
    release_status = cudaSuccess;
    REQUIRE(storage.ReleaseAll(release).released());
    CHECK(releases == std::vector<unsigned>{9U, 17U, 17U, 9U});
  }
  SECTION("abandoned candidates retire before the incumbent") {
    REQUIRE(storage.AllocateCandidate([&](unsigned& handle) { return allocate(handle, 16U); })
                .released());
    REQUIRE(storage.ReleaseAll(release).released());
    CHECK(releases == std::vector<unsigned>{17U, 9U});
  }
  REQUIRE(storage.ReleaseAll(release).released());
  CHECK(storage.empty());
}

TEST_CASE("Registered local storage preserves portable high-water registration",
          "[frameworks][gpu][pinned][hardware]") {
  if (cuInit(0) != CUDA_SUCCESS)
    SKIP("CUDA unavailable; pinned host placement remains unverified");
  int count{};
  REQUIRE(cuDeviceGetCount(&count) == CUDA_SUCCESS);
  if (!count)
    SKIP("No CUDA-visible device; pinned host placement remains unverified");
  CUdevice device;
  REQUIRE(cuDeviceGet(&device, 0) == CUDA_SUCCESS);
  CUcontext context;
  REQUIRE(cuDevicePrimaryCtxRetain(&context, device) == CUDA_SUCCESS);

  struct PrimaryLease {
    CUdevice device;

    ~PrimaryLease() { (void)cuDevicePrimaryCtxRelease(device); }
  } lease{device};

  const auto selected = mmltk::frameworks::gpu::test_support::selected_test_device(
      0, mmltk::common::system::NumaTopology::Capture());
  mmltk::frameworks::gpu::PinnedHostBuffer host(
      context, selected.placement, true,
      +[](void* data, std::size_t bytes, unsigned flags) -> CUresult {
        if (bytes > mmltk::common::system::host_page_size())
          return CUDA_ERROR_OUT_OF_MEMORY;
        return cuMemHostRegister(data, bytes, flags);
      });
  host.ensure_bytes(64);
  auto* first = host.data();
  REQUIRE(first);
  const auto check_portable = [&](void* storage) {
    REQUIRE(cuCtxPushCurrent(context) == CUDA_SUCCESS);
    bool bound = true;
    mmltk::testsupport::ScopedTestCleanup pop_context{[&] {
      if (bound) {
        CUcontext ignored{};
        (void)cuCtxPopCurrent(&ignored);
      }
    }};
    unsigned flags{};
    REQUIRE(cuMemHostGetFlags(&flags, storage) == CUDA_SUCCESS);
    CHECK((flags & CU_MEMHOSTREGISTER_PORTABLE) != 0);
    CUcontext popped{};
    REQUIRE(cuCtxPopCurrent(&popped) == CUDA_SUCCESS);
    bound = false;
    CHECK(popped == context);
  };
  check_portable(first);
  host.ensure_bytes(32);
  CHECK(host.data() == first);
  CHECK(host.node() == selected.placement.numa_node);
  CHECK_THROWS_AS(host.ensure_bytes(std::numeric_limits<std::size_t>::max()), std::bad_alloc);
  CHECK(host.data() == first);
  const auto capacity = host.capacity_bytes();
  CHECK_THROWS_AS(host.ensure_bytes(capacity + 1U), std::runtime_error);
  CHECK(host.data() == first);
  CHECK(host.capacity_bytes() == capacity);
  check_portable(first);
  REQUIRE(host.ReleaseSettled() == CUDA_SUCCESS);
  CHECK(host.data() == nullptr);
  namespace gpu = mmltk::frameworks::gpu;
  const mmltk::common::system::ScopedExecutionPolicy placement(
      gpu::test_support::selected_test_execution_policy(0));
  gpu::CudaContextScope scope({});
  scope.Run([&] {
    scope.Select(context);
    for (unsigned mode = 0; mode != 3U; ++mode) {
      const bool placed = mode != 0U;
      const bool portable = mode == 2U;
      auto pages = gpu::PinnedHostBuffer::ForExecution(placed ? &selected : nullptr, portable,
                                                       "select test host registration");
      pages->ensure_bytes(64U);
      auto* original = pages->data();
      REQUIRE(original);
      CHECK(pages->node() == selected.placement.numa_node);
      unsigned flags{};
      REQUIRE(cuMemHostGetFlags(&flags, original) == CUDA_SUCCESS);
      CHECK(((flags & CU_MEMHOSTREGISTER_PORTABLE) != 0) == (!placed || portable));
      pages->ensure_bytes(32U);
      CHECK(pages->data() == original);
      REQUIRE(pages->ReleaseSettled() == CUDA_SUCCESS);
      CHECK(pages->data() == nullptr);
      CHECK(scope.Current() == context);
    }
  });
}

TEST_CASE("registered pages report explicit and final-borrower retirement through one authority",
          "[frameworks][gpu][pinned][hardware]") {
  namespace gpu = mmltk::frameworks::gpu;
  gpu::test_support::IsolatedTestDevice device;
  device.context.Bind();
  const int failure = GENERATE(0, 1, 2, 3, 4);
  gpu::test_support::PinnedHostFault fault(
      {.synchronize = failure == 1,
       .unregister_call = failure == 2 || failure == 4 ? std::optional<unsigned>{0U} : std::nullopt,
       .restore = failure == 3});
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(3U);
  const auto operations = fault.operations();
  CUcontext context{};
  REQUIRE(cuCtxGetCurrent(&context) == CUDA_SUCCESS);
  auto owner = std::make_unique<gpu::PinnedHostBuffer>(context, device.execution.placement, true,
                                                       &cuMemHostRegister, authority, operations);
  owner->ensure_bytes(64U);
  const auto address = owner->data();
  REQUIRE(address);
  fault.Arm();
  if (failure == 1) {
    owner.reset();
    CHECK(fault.synchronizations() == 1U);
    CHECK(fault.unregisters() == 0U);
  } else if (failure == 0) {
    CHECK(owner->ReleaseSettled() == CUDA_SUCCESS);
    CHECK(owner->ReleaseSettled() == CUDA_SUCCESS);
    owner.reset();
    CHECK(fault.unregisters() == 1U);
    CHECK(fault.synchronizations() == 0U);
  } else {
    const auto cause = failure == 3 ? CUDA_ERROR_CONTEXT_IS_DESTROYED : CUDA_ERROR_UNKNOWN;
    if (failure == 4) {
      CHECK_THROWS_AS(owner->try_ensure_settled_bytes(owner->capacity_bytes() + 1), gpu::CudaError);
    } else
      CHECK(owner->ReleaseSettled() == cause);
    CHECK(authority->fact().first_failure == static_cast<cudaError_t>(cause));
    CHECK(owner->data() == address);
    const auto calls = fault.unregisters();
    CHECK(owner->ReleaseSettled() != CUDA_SUCCESS);
    owner.reset();
    CHECK(fault.unregisters() == calls);
  }
  CHECK(authority->admission_open() == (failure == 0));
  CHECK(authority->fact().occupancy == (failure == 0 ? 0U : 1U));
}

TEST_CASE("Settled page growth reuses, refuses, and recovers while another CUDA stream is pending",
          "[frameworks][gpu][pinned][hardware]") {
  namespace gpu = mmltk::frameworks::gpu;
  namespace test = mmltk::testsupport;
  gpu::test_support::IsolatedTestDevice owner, other(owner.execution);
  owner.context.Bind();
  CUcontext owning{};
  REQUIRE(cuCtxGetCurrent(&owning) == CUDA_SUCCESS);
  gpu::test_support::PinnedHostFault observation({.synchronize = true});
  const auto page = mmltk::common::system::host_page_size();
  gpu::PinnedHostBuffer host(
      owning, owner.execution.placement, false,
      +[](void* address, std::size_t bytes, unsigned flags) {
        return bytes > 2 * mmltk::common::system::host_page_size()
                   ? CUDA_ERROR_OUT_OF_MEMORY
                   : cuMemHostRegister(address, bytes, flags);
      },
      {}, observation.operations());
  host.ensure_bytes(64);
  auto* first = host.data();
  observation.Arm();
  other.context.Bind();
  CUcontext caller{};
  REQUIRE(cuCtxGetCurrent(&caller) == CUDA_SUCCESS);
  REQUIRE(caller != owning);
  CUstream stream{};
  REQUIRE(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS);
  test::TestGate pending("unrelated GPU work");
  test::ScopedTestCleanup finish([&] {
    pending.Release();
    static_cast<void>(cuStreamSynchronize(stream));
    static_cast<void>(cuStreamDestroy(stream));
  });
  REQUIRE(cuLaunchHostFunc(stream, test::TestGate::WaitCallback<>, &pending) == CUDA_SUCCESS);
  REQUIRE(pending.WaitEntered(std::chrono::seconds(10)));
  auto growth = mmltk::testsupport::launch_async([&] {
    test::require_condition(cuCtxSetCurrent(caller) == CUDA_SUCCESS, "bind caller context");
    test::require_condition(host.try_ensure_settled_bytes(32) && host.data() == first,
                            "reuse warm registered pages");
    test::require_condition(
        host.try_ensure_settled_bytes(page + 1) && host.capacity_bytes() == 2 * page,
        "grow settled pages");
    test::require_condition(
        !host.try_ensure_settled_bytes(2 * page + 1) && !host.data() && host.capacity_bytes() == 0,
        "release old pages before refused growth");
    test::require_condition(
        host.try_ensure_settled_bytes(64) && host.data() && host.capacity_bytes() == page,
        "retry smaller reservation");
    CUcontext restored{};
    test::require_condition(cuCtxGetCurrent(&restored) == CUDA_SUCCESS && restored == caller,
                            "restore caller context after growth");
  });
  const auto unblock = release_on_exit(pending);
  test::await_test_future(growth, "settled page growth", std::chrono::seconds(10));
  CHECK(cuStreamQuery(stream) == CUDA_ERROR_NOT_READY);
  CHECK(observation.synchronizations() == 0U);
  CHECK(observation.unregisters() == 2U);
  CHECK(host.ReleaseSettled() == CUDA_SUCCESS);
}
}  // namespace
