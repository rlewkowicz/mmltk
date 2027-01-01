#pragma once
#include <catch2/catch_test_macros.hpp>
#include <cuda_runtime_api.h>
#include <cstddef>
#include <expected>
#include <type_traits>
#include <memory>
#include <ostream>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <stdexcept>
#include <utility>
// Only for the Catch thread. Catch keeps the assertion location at the caller
// and stringifies the captured result only when the reporter requests it.
#define MMLTK_REQUIRE_CUDA(call) REQUIRE((::mmltk::testsupport::CudaCallResult{(call), #call}))

namespace mmltk::testsupport {
// CUDA C++ adds typed overloads. Select the exact runtime ABI at the declaration.
using AsyncCopy = cudaError_t(void*, const void*, std::size_t, cudaMemcpyKind, cudaStream_t);
static_assert(std::is_same_v<decltype(static_cast<AsyncCopy*>(&cudaMemcpyAsync)), AsyncCopy*>);

struct CudaCallResult final {
  cudaError_t status;
  const char* operation;

  [[nodiscard]] explicit operator bool() const noexcept { return status == cudaSuccess; }

  friend std::ostream& operator<<(std::ostream& out, const CudaCallResult& result) {
    out << result.operation << " status=" << static_cast<int>(result.status);
    if (!result)
      out << " (" << cudaGetErrorString(result.status) << ')';
    return out;
  }
};

// Keep the assertion at the acquisition site. A worker supplies its own
// throwing status check, so its instantiation has no Catch calls.
#define MMLTK_CHECK_CUDA_RESOURCE(check, call)               \
  do {                                                       \
    if constexpr (std::is_null_pointer_v<decltype(check)>) { \
      MMLTK_REQUIRE_CUDA(call);                              \
    } else {                                                 \
      (check)((call), #call);                                \
    }                                                        \
  } while (false)

template <class T, class Check = std::nullptr_t>
[[nodiscard]] auto allocate_cuda_test_object(Check check = nullptr) {
  T* device = nullptr;
  MMLTK_CHECK_CUDA_RESOURCE(check, cudaMalloc(reinterpret_cast<void**>(&device), sizeof(T)));
  auto release = [](T* value) {
    static_cast<void>(cudaFree(value));
  };
  return std::unique_ptr<T, decltype(release)>(device, release);
}

template <class T>
[[nodiscard]] auto allocate_zeroed_cuda_test_object(cudaStream_t stream) {
  auto object = allocate_cuda_test_object<T>();
  MMLTK_REQUIRE_CUDA(cudaMemsetAsync(object.get(), 0, sizeof(T), stream));
  return object;
}

inline void cuda_check(cudaError_t status, const char* = nullptr) {
  if (status != cudaSuccess)
    throw std::runtime_error(cudaGetErrorString(status));
}

template <class Handle>
class ScopedCudaTestHandle final {
  static constexpr bool stream = std::is_same_v<Handle, cudaStream_t>;
  static_assert(stream || std::is_same_v<Handle, cudaEvent_t>);

public:
  template <class Check = std::nullptr_t>
  explicit ScopedCudaTestHandle(int device = -1, Check check = nullptr) {
    if (device >= 0)
      MMLTK_CHECK_CUDA_RESOURCE(check, cudaSetDevice(device));
    if constexpr (stream) {
      MMLTK_CHECK_CUDA_RESOURCE(check, cudaStreamCreateWithFlags(&handle_, cudaStreamNonBlocking));
    } else {
      MMLTK_CHECK_CUDA_RESOURCE(check, cudaEventCreateWithFlags(&handle_, cudaEventDisableTiming));
    }
  }

  ~ScopedCudaTestHandle() { static_cast<void>(close()); }

  ScopedCudaTestHandle(const ScopedCudaTestHandle&) = delete;
  ScopedCudaTestHandle& operator=(const ScopedCudaTestHandle&) = delete;

  [[nodiscard]] Handle get() const noexcept { return handle_; }

  [[nodiscard]] cudaError_t close() noexcept {
    const auto handle = std::exchange(handle_, nullptr);
    if (!handle)
      return cudaSuccess;
    if constexpr (stream)
      return cudaStreamDestroy(handle);
    else
      return cudaEventDestroy(handle);
  }

private:
  Handle handle_ = nullptr;
};

using ScopedTestStream = ScopedCudaTestHandle<cudaStream_t>;
using ScopedTestEvent = ScopedCudaTestHandle<cudaEvent_t>;
#undef MMLTK_CHECK_CUDA_RESOURCE

[[nodiscard]] inline std::expected<int, cudaError_t> classify_cuda_device_count(
    const cudaError_t status, const int count) {
  if (status == cudaErrorNoDevice || status == cudaErrorInsufficientDriver) {
    return 0;
  }
  if (status != cudaSuccess || count < 0) {
    return std::unexpected(status);
  }
  return count;
}

[[nodiscard]] inline int checked_cuda_device_count() {
  int count = 0;
  const auto status = cudaGetDeviceCount(&count);
  const auto result = classify_cuda_device_count(status, count);
  if (!result)
    FAIL((CudaCallResult{status, "cudaGetDeviceCount"}) << ", count=" << count);
  return *result;
}

[[nodiscard]] constexpr const char* cuda_skip_reason(
    const char* reason = "CUDA unavailable") noexcept {
  return reason;
}

#define MMLTK_SKIP_IF_NO_CUDA(...)                               \
  do {                                                           \
    if (::mmltk::testsupport::checked_cuda_device_count() == 0)  \
      SKIP(::mmltk::testsupport::cuda_skip_reason(__VA_ARGS__)); \
  } while (false)

[[nodiscard]] inline int configured_cuda_test_device() {
  const char* selected = std::getenv("MMLTK_CUDA_TEST_DEVICE");
  if (!selected)
    return 0;
  char* end{};
  const auto ordinal = std::strtol(selected, &end, 10);
  REQUIRE((*selected && !*end && ordinal >= 0 && ordinal < checked_cuda_device_count()));
  return static_cast<int>(ordinal);
}

[[nodiscard]] inline std::string select_cuda_test_device(const int ordinal) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(ordinal));
  cudaDeviceProp device{};
  MMLTK_REQUIRE_CUDA(cudaGetDeviceProperties(&device, ordinal));
  return "CUDA device " + std::to_string(ordinal) + ": " + device.name + ", CC " +
         std::to_string(device.major) + '.' + std::to_string(device.minor);
}

// These checks may run on worker threads, where Catch assertions are disabled.
// Preserve the operation text and the existing process-abort failure policy.
inline void cuda_require(cudaError_t err, const char* expr) {
  if (err == cudaSuccess) {
    return;
  }
  std::fprintf(stderr, "CUDA call failed: %s: %s\n", expr, cudaGetErrorString(err));
  std::abort();
}
}  // namespace mmltk::testsupport

#define CUDA_ASSERT_OK(call) ::mmltk::testsupport::cuda_require((call), #call)
