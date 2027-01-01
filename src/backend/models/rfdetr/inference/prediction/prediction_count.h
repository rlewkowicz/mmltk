#pragma once
#include <memory>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <vector>
#include <torch/types.h>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "backend/ml/cuda/numa_host_tensor.h"

namespace mmltk::backend::models::rfdetr {
/// Selects when the device count is copied to the registered host slot.
enum class CountReadback : std::uint8_t {
  /// Queues an asynchronous scalar copy at publication time.
  Immediate,
  /// Publishes pending scalar addresses for copy during captured execution replay.
  Replay
};

/// Retains registered count storage and device scalar sources until the last pending view releases
/// this batch.
class PredictionCountStorage final : public std::enable_shared_from_this<PredictionCountStorage> {
public:
  /// Allocates count slots for the selected device with optional retirement and host registration
  /// controls.
  PredictionCountStorage(int device, std::size_t capacity,
                         std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> = {},
                         mmltk::frameworks::gpu::PinnedHostBuffer::Operations = {});
  /// Disallows duplicating registered storage and its device sources.
  PredictionCountStorage(const PredictionCountStorage&) = delete;
  /// Prevents replacing borrowed count slots by assignment.
  PredictionCountStorage& operator=(const PredictionCountStorage&) = delete;
  /// Creates terminal retirement authority sized for independently retained result graphs.
  [[nodiscard]] static std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner> MakeRetirement(
      std::size_t retained_count_slots);
  /// Reports the first terminal failure or success while admission remains open.
  [[nodiscard]] static ml::runtime::RuntimeStatus RetirementStatus(
      const frameworks::gpu::TerminalCudaRetirementOwner*) noexcept;
  /// Prepares a shared batch with sufficient count slots without invalidating externally retained
  /// views.
  static void Prepare(std::shared_ptr<PredictionCountStorage>&, std::size_t count, int device,
                      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> = {},
                      mmltk::frameworks::gpu::PinnedHostBuffer::Operations = {});
  /// Publishes a pending count at a valid slot, requiring one contiguous rank-one INT64 value on
  /// the selected CUDA device and positive output capacity.
  void Publish(std::size_t index, const torch::Tensor&,
               mmltk::backend::ml::runtime::AnalysisAnnotationStorage&,
               CountReadback = CountReadback::Immediate);
  /// Releases the settled allocation only for a sole shared owner, returning CUDA_ERROR_NOT_READY
  /// otherwise.
  [[nodiscard]] CUresult ReleaseSettled() noexcept;
  /// Drops lane ownership without invalidating borrowed counts and retains it if physical release
  /// fails.
  [[nodiscard]] static ml::runtime::RuntimeStatus ReleaseOwner(
      std::shared_ptr<PredictionCountStorage>& owner,
      const frameworks::gpu::TerminalCudaRetirementOwner* retirement) noexcept;

private:
  /// Registered NUMA allocation shared by pending host scalar views.
  mmltk::backend::ml::cuda::NumaHostTensor storage_;
  /// Host tensor exposing all count positions in that allocation.
  torch::Tensor host_;
  /// Source tensors retained for outstanding asynchronous scalar copies.
  std::vector<torch::Tensor> devices_;
  /// CUDA ordinal required of each published count.
  int device_index_;
};
}  // namespace mmltk::backend::models::rfdetr
