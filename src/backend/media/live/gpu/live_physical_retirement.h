#pragma once
#include <cuda_runtime_api.h>
#include <utility>

namespace mmltk::backend::media::live {
/// Release a nonempty handle and clear it only on success, treating an empty handle as already
/// released.
template <class Handle, class Release>
[[nodiscard]] cudaError_t release_live_cuda_handle(Handle& handle, Release&& release) noexcept {
  if (handle == Handle{})
    return cudaSuccess;
  const auto status = std::forward<Release>(release)(handle);
  if (status == cudaSuccess)
    handle = Handle{};
  return status;
}
}  // namespace mmltk::backend::media::live
