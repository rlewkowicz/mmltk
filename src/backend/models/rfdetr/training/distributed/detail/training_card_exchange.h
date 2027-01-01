#pragma once
#include "training_collective.h"
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <vector>
#include <torch/types.h>
#include <c10/util/intrusive_ptr.h>
#include <ATen/cuda/CUDAEvent.h>
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

/// Provides the LibTorch distributed types used by the card representative.
namespace c10d {
/// Retains the asynchronous backend submission until its completion can be established.
class Work;
/// Provides the representative's cross-card communication primitives.
class Backend;
}  // namespace c10d

namespace mmltk::backend::models::rfdetr::detail {
struct TrainingPublicationTiming;

/// Exchanges one shared same-card CUDA allocation using socket metadata and event epochs, leaving
/// cross-card communication to the representative.
class TrainingCardExchange final {
public:
  /// Takes a local socket and positive millisecond timeout, exchanging IPC handles and reporting
  /// setup failures before aborting.
  TrainingCardExchange(int device, bool representative, common::io::ScopedFd channel,
                       std::chrono::milliseconds timeout,
                       std::function_ref<void(std::exception_ptr)> report);
  /// Aborts an unclosed exchange and transfers exposed resources to terminal CUDA custody.
  ~TrainingCardExchange();
  /// Prevents copying a live peer connection and its CUDA mappings.
  TrainingCardExchange(const TrainingCardExchange&) = delete;
  /// Forbids overwriting a card exchange by duplicating another endpoint.
  TrainingCardExchange& operator=(const TrainingCardExchange&) = delete;
  /// Orders one contiguous packet through IPC and any representative collective. Keep callback data
  /// alive until the stream invokes the release callback.
  void Submit(std::vector<torch::Tensor>&, TrainingCollective, c10d::Backend*,
              c10::intrusive_ptr<c10d::Work>&, at::cuda::CUDAEvent& input,
              at::cuda::CUDAEvent& output, void (*complete)(void*), void* pending,
              TrainingPublicationTiming* timing);
  /// Drains both endpoints and acknowledges closure of imported resources before freeing exports.
  void Shutdown();
  /// Interrupts socket work once without claiming that outstanding CUDA work has finished.
  void Abort() noexcept;

private:
  struct State;
  /// Reserved destination for exposed resources when orderly shutdown fails.
  frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Retains the stream, socket, allocation and event handles through shutdown or retirement.
  std::shared_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
