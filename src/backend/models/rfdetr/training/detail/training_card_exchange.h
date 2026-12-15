#pragma once
#include <chrono>
#include <exception>
#include <functional>
#include <cstdint>
#include <memory>
#include <vector>
#include <torch/types.h>
#include <c10/util/intrusive_ptr.h>
#include <ATen/cuda/CUDAEvent.h>
#include <cuda_runtime_api.h>
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace c10d { class Work; class Backend; }
namespace mmltk::backend::models::rfdetr::detail {
struct TrainingPublicationTiming final {
 at::cuda::CUDAEvent begin{cudaEventDefault},end{cudaEventDefault};
 bool recorded{};
 // Timing is optional even on a measured run. Never convert a missing
 // sample into a failed (or successful) application join.
 void start(auto stream) noexcept {
  try {begin.record(stream); recorded=true;} catch (...) {recorded=false;}
 }
 void finish(auto stream) noexcept {
  if (recorded) try {end.record(stream);} catch (...) {recorded=false;}
 }
};
enum class CardPhase : std::uint32_t { Contribution, Consumed, Result, Released, Drained, Closed };
struct CardTurn final {
 std::uint64_t epoch{},bytes{},offset{};
 CardPhase phase{};
 std::int32_t dtype{};
 bool broadcast{},card_only{};
 std::int32_t moment_card{-1};
 bool operator==(const CardTurn&) const = default;
};
// One same-card IPC allocation. The representative alone has a cross-card
// communicator. The socket only carries recorded event epochs and metadata.
class TrainingCardExchange final {
public:
 TrainingCardExchange(int device,bool representative,common::io::ScopedFd channel,std::chrono::milliseconds timeout,
                      std::function_ref<void(std::exception_ptr)> report);
 ~TrainingCardExchange();
 TrainingCardExchange(const TrainingCardExchange&)=delete;
 TrainingCardExchange& operator=(const TrainingCardExchange&)=delete;
 void Submit(std::vector<torch::Tensor>&,bool broadcast,bool card_only,int moment_card,c10d::Backend*,c10::intrusive_ptr<c10d::Work>&,
             at::cuda::CUDAEvent& input,at::cuda::CUDAEvent& output,void (*complete)(void*),void* pending,TrainingPublicationTiming* timing);
 void Shutdown();
 void Abort() noexcept;
private:
 struct State;
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_=frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
