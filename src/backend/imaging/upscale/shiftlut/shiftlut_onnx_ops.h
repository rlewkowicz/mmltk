#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

/// Declare the ONNX Runtime options type used to register the lookup domain.
namespace Ort {
/// Accept the runtime's options by reference without requiring its full API in this header.
struct SessionOptions;
}  // namespace Ort

namespace mmltk::backend::imaging::upscale::shiftlut {
/// Retain the custom domain and device storage across graph fallback. Settle submitted work before
/// releasing tables and keep the domain alive through session destruction.
class Operators final {
public:
  /// Enable optional decision capture by pixel capacity and borrow an optional allocation counter
  /// that must outlive the owner.
  explicit Operators(std::size_t decision_capacity_pixels = 0,
                     std::uint64_t* allocation_counter = nullptr);
  /// Destroy the custom domain after dependent sessions are finished and release any residual
  /// storage.
  ~Operators();
  /// Keep the custom operation registration and storage under a single owner.
  Operators(const Operators&) = delete;
  /// Prevent replacement of a domain referenced by active session options.
  Operators& operator=(const Operators&) = delete;
  /// Attach the retained custom domain to options before creating a session.
  void Register(Ort::SessionOptions&);
  /// Release the installed device tables and scratch after provider settlement and return the CUDA
  /// result.
  cudaError_t Release() noexcept;
  /// Copy captured signed lookup decisions into host storage after inference settles, rejecting
  /// empty or oversized requests.
  cudaError_t ReadDecisions(std::span<std::int8_t>) noexcept;

private:
  struct Impl;
  /// Exclusive state retaining the registration and resident device allocation.
  std::unique_ptr<Impl> impl_;
};

/// Register verification operators and configure the CUDA device and user stream with optional
/// graph capture and TF32 disabled.
void configure_verification_session(Operators&, Ort::SessionOptions&, int device,
                                    bool enable_cuda_graph, cudaStream_t);
}  // namespace mmltk::backend::imaging::upscale::shiftlut
