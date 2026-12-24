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
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace c10d {
class Work;
class Backend;
}  // namespace c10d
namespace mmltk::backend::models::rfdetr::detail {
struct TrainingPublicationTiming;
// One same-card IPC allocation. The representative alone has a cross-card
// communicator. The socket only carries recorded event epochs and metadata.
class TrainingCardExchange final {
public:
 TrainingCardExchange(int device, bool representative, common::io::ScopedFd channel, std::chrono::milliseconds timeout, std::function_ref<void(std::exception_ptr)> report);
 ~TrainingCardExchange();
 TrainingCardExchange(const TrainingCardExchange&) = delete;
 TrainingCardExchange& operator=(const TrainingCardExchange&) = delete;
 void Submit(std::vector<torch::Tensor>&, TrainingCollective, c10d::Backend*, c10::intrusive_ptr<c10d::Work>&, at::cuda::CUDAEvent& input, at::cuda::CUDAEvent& output, void (*complete)(void*),
  void* pending, TrainingPublicationTiming* timing);
 void Shutdown();
 void Abort() noexcept;

private:
 struct State;
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
