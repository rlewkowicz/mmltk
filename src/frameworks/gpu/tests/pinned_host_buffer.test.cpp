#include "src/frameworks/gpu/tests/pinned_host_fault.h"
#include "src/test_support/async_test_utils.hpp"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/tests/device_execution_fixture.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda.h>
#include <chrono>
#include <future>
#include <limits>
#include "src/common/system/numa_memory.h"
namespace {
TEST_CASE("Registered local storage preserves portable high-water registration", "[frameworks][gpu][pinned][hardware]") {
 if (cuInit(0) != CUDA_SUCCESS) SKIP("CUDA unavailable; pinned host placement remains unverified");
 int count{};
 REQUIRE(cuDeviceGetCount(&count) == CUDA_SUCCESS);
 if (!count) SKIP("No CUDA-visible device; pinned host placement remains unverified");
 CUdevice device;
 REQUIRE(cuDeviceGet(&device, 0) == CUDA_SUCCESS);
 CUcontext context;
 REQUIRE(cuDevicePrimaryCtxRetain(&context, device) == CUDA_SUCCESS);
 struct PrimaryLease {
  CUdevice device;
  ~PrimaryLease() { (void)cuDevicePrimaryCtxRelease(device); }
 } lease{device};
 const auto selected = mmltk::frameworks::gpu::test_support::selected_test_device(0, mmltk::common::system::NumaTopology::Capture());
 mmltk::frameworks::gpu::PinnedHostBuffer host(context, selected.placement, true, +[](void* data, std::size_t bytes, unsigned flags) -> CUresult {
  if (bytes > mmltk::common::system::host_page_size()) return CUDA_ERROR_OUT_OF_MEMORY;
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
}
TEST_CASE("registered pages report explicit and final-borrower retirement through one authority", "[frameworks][gpu][pinned][hardware]") {
 namespace gpu = mmltk::frameworks::gpu;
 gpu::test_support::IsolatedTestDevice device;
 device.context.Bind();
 const int failure = GENERATE(0, 1, 2, 3, 4);
 gpu::test_support::PinnedHostFault fault({.synchronize = failure == 1, .unregister_call = failure == 2 || failure == 4 ? std::optional<unsigned>{0U} : std::nullopt, .restore = failure == 3});
 auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(3U);
 const auto operations = fault.operations();
 CUcontext context{};
 REQUIRE(cuCtxGetCurrent(&context) == CUDA_SUCCESS);
 auto owner = std::make_unique<gpu::PinnedHostBuffer>(context, device.execution.placement, true, &cuMemHostRegister, authority, operations);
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
TEST_CASE("Settled page growth reuses, refuses, and recovers while another CUDA stream is pending", "[frameworks][gpu][pinned][hardware]") {
 namespace gpu = mmltk::frameworks::gpu;
 namespace test = mmltk::testsupport;
 gpu::test_support::IsolatedTestDevice owner, other(owner.execution);
 owner.context.Bind();
 CUcontext owning{};
 REQUIRE(cuCtxGetCurrent(&owning) == CUDA_SUCCESS);
 gpu::test_support::PinnedHostFault observation({.synchronize = true});
 const auto page = mmltk::common::system::host_page_size();
 gpu::PinnedHostBuffer host(owning, owner.execution.placement, false, +[](void* address, std::size_t bytes, unsigned flags) {
  return bytes > 2 * mmltk::common::system::host_page_size() ? CUDA_ERROR_OUT_OF_MEMORY : cuMemHostRegister(address, bytes, flags);
 }, {}, observation.operations());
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
 REQUIRE(cuLaunchHostFunc(stream, [](void* gate) { static_cast<test::TestGate*>(gate)->receipt().ArriveAndWait(); }, &pending) == CUDA_SUCCESS);
 REQUIRE(pending.WaitEntered(std::chrono::seconds(10)));
 auto growth = std::async(std::launch::async, [&] {
  test::require_condition(cuCtxSetCurrent(caller) == CUDA_SUCCESS, "bind caller context");
  test::require_condition(host.try_ensure_settled_bytes(32) && host.data() == first, "reuse warm registered pages");
  test::require_condition(host.try_ensure_settled_bytes(page + 1) && host.capacity_bytes() == 2 * page, "grow settled pages");
  test::require_condition(!host.try_ensure_settled_bytes(2 * page + 1) && !host.data() && host.capacity_bytes() == 0, "release old pages before refused growth");
  test::require_condition(host.try_ensure_settled_bytes(64) && host.data() && host.capacity_bytes() == page, "retry smaller reservation");
  CUcontext restored{};
  test::require_condition(cuCtxGetCurrent(&restored) == CUDA_SUCCESS && restored == caller, "restore caller context after growth");
 });
 test::ScopedTestCleanup unblock([&] { pending.Release(); });
 test::await_test_future(growth, "settled page growth", std::chrono::seconds(10));
 CHECK(cuStreamQuery(stream) == CUDA_ERROR_NOT_READY);
 CHECK(observation.synchronizations() == 0U);
 CHECK(observation.unregisters() == 2U);
 CHECK(host.ReleaseSettled() == CUDA_SUCCESS);
}
}  // namespace
